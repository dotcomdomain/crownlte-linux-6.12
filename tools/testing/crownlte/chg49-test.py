#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
chg-49: owner gates G-CHG-CURRENT (+ 9 V sub-switch) and G-CHG-CV against 4.9
and against absolute safety invariants (fix round 1, Sol R1-S6; fix round 2,
Sol R2-S6/S7/S8 and the bounded recovery).

The harness compiles, cut out of drivers/power/supply/max77705-ro-battery.c,
the driver's own structs, mx_read()/mx_read_u8()/mx_fg_word(), the three real
writers (mx_chg_wdt_kick_write(), mx_chg_restart_write(), mx_chg49_write()),
the real sample (mx_update() -> mx_sample(): the fuel gauge words, the
thermistor ADC path, the charger and USB-C registers, the classification) and
the whole poll path from mx_kick_supervise() down (the 4.9 policy step,
chg-49, its recovery, the kick, G-CHG-RESTART, the wakeup source),
mx_aicl_work(), mx_chg49_arm() and the unbind paths. They run over a stub
SMBus transport: a MAX77705 charger register file with a watchdog (no kick for
80 s while charging: CHG_DTLS 0x0B until CHG is set again), a fuel gauge
(VCELL, current, RepSOC, STATUS.BST), linear thermistor tables, weak sources
(above their capacity: AICL active, or the input collapses to undervoltage
with or without CHGIN_OK), per-read failures, read and write failure bursts,
write / read-back / fallback failures (also inside the AICL worker), an
unreadable USB-C status and registers changed behind the driver.

The USB-C boost (int15 G-OTG) is a second writer of CNFG_00 (OTG|BOOST) and
CNFG_02 (OTG_ILIM 7:6), each step an RMW under the shared CHG_CNFG lock: setup
(OTG_ILIM 900 mA, saved), boost on, boost off, restore. Between runs ('O'),
preempting the battery driver right after its n-th read of the register
('Q': blocked until the driver's unlock when it holds the lock, else inside
its read-modify-write), or holding the lock mid-RMW across a battery run
('L': it finishes when the driver takes the lock, else after the run).

Event order (fix round 2, Sol R2-S6): the AICL work runs on its own 100 ms
timeline; before any event at time t, every work item due at or before t
runs with the world as it was (an item due exactly at t ran first: it was
queued earlier); then the event is installed. queue_delayed_work() keeps a
pending item's deadline (kernel semantics).

Checked after every poll, every AICL worker run and the unbind (absolute
invariants, independent of what the fallback is expected to do):
  I1 writer confinement: only charger 0x69 registers CNFG_00 bit 0 (CHG),
     CNFG_06 bits 1:0 (WDTCLR), CNFG_02/03/09 fields, CNFG_04 field 4350 or
     4150 mV; never a CNFG_00 mode bit, never CNFG_02 OTG_ILIM (viol 256);
     every CNFG_02 write and chg-49's CNFG_00 writes under the shared lock
     (128; nesting / unheld release 64); the boost's RMW never finds a chg-49
     field changed under its lock (512);
  I2 input limit and charging current never above 4.9's cap for the cable
     actually attached (ground truth) and the 4.9 policy state (also after a
     worker run, while the world is the one of the last poll);
  I3 CV <= 4150 mV whenever 4.9's float voltage is the swelling 4150 mV;
  I4 no field rises while 4.9 has charging off, the kick's battery/input
     checks fail, the USB-C status is unreadable, the input sags, after a
     fallback or during a recovery (the unplug excepted); the worker only
     lowers;
  I5 a kick only in a verified safe state;
  I6 a safety stop clears CNFG_00 CHG in the same run (unless that write
     failed on a transfer error: then again at every poll); CHG stays
     cleared while a recovery waits; no kick while unsafe, in the poll that
     recovered, or after the latch; a recovery ends with CHG set, every field
     at most the conservative values and 4.9's CV;
  I7 unbind: input and charging current at most the conservative values,
     no CV raise;
  I8 after a fallback (outside a safety stop): input and charging current at
     most the conservative values;
  I9 a failed chg-49 write is never ignored (fallback or safety stop after
     the run); a failed fallback write always ends in the safety stop;
  I10 without a fault source (injection, read/write failures, a register
     changed behind the driver) never a fallback or a safety stop: the boost
     and its transition windows included.
On clean sequences (no injection, no read failure, no weak source, no boost)
also 4.9 parity: the registers equal 4.9's values whenever 4.9 charges, the
kick decision equals 4.9's, the safety timer equals 4.9's.

Every Sol R1 and R2 reproduction is a named scenario.

Usage: chg49-test.py [--src TREE] [--seqs N] [--polls N] [--seed S]
"""
import argparse
import bisect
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
         "mx_fg_word", "conv_vcell", "conv_vbyp", "conv_current", "conv_temp", "conv_soc_dp", "conv_soc_cp",
         "conv_cap_mah", "conv_chgin_ilim", "conv_wcin_ilim", "conv_float_mv", "conv_chg_cc_ma",
         "chg_dtls_status", "chg_dtls_name", "mx_fg_capacity", "mx_temp_health", "mx_adc_read_one",
         "mx_adc_avg", "mx_adc_to_temp", "mx_sample_therm", "mx_sample", "mx_sample_fresh",
         "mx_kick_therm_bad", "t49_event", "t49_off",
         "t49_set_status", "t49_set_charge", "t49_cisd_check", "t49_input_health", "t49_safety_step",
         "t49_recharge_due", "mx_kick_t49", "mx_kick_t49_limit", "mx_cnfg00_ok", "mx_c00_ref_init",
         "mx_c00_ref_check", "mx_kick_batt_input",
         "c49_ilim_code", "c49_cc_code", "c49_to_code", "c49_cv_code", "conv_topoff_ma", "mx_c49_live",
         "mx_chg49_type", "mx_chg49_table", "mx_c49_cons", "mx_c49_cv", "mx_chg49_target", "mx_c49_own",
         "mx_c49_shared", "mx_c49_idx", "mx_c49_transport", "mx_chg49_set",
         "mx_c49_exp", "mx_c49_smp", "mx_c49_code", "mx_chg49_chg_off", "mx_chg49_chg_on",
         "mx_chg49_unsafe", "mx_chg49_retry_off", "mx_chg49_fail", "mx_kick_regs", "mx_chg49_recover", "mx_chg49_apply",
         "mx_chg49_verify", "mx_chg49_rp", "mx_c49_sagging", "mx_chg49_step", "mx_kick_check",
         "mx_kick_send", "mx_chg_restart_on", "mx_chg_on_owed", "mx_chg_restart_gate",
         "mx_chg_restart_unbind", "mx_chg_restart", "mx_kick_ws", "mx_kick_supervise", "mx_aicl_work",
         "mx_chg49_arm", "mx_chg49_unbind", "mx_otg_closed_check", "mx_update")
BLOCKS = (r"^enum mx_cable \{.*?^\};\n", r"^enum mx_therm_id \{.*?^\};\n", r"^enum c49_type \{.*?^\};\n",
          r"^static const char \* const c49_type_name.*?^\};\n", r"^struct mx_c49 \{.*?^\};\n",
          r"^static const char c49_deferred\[\].*?;\n",
          r"^static const char c49_e_rd\[\] = .*?^static const char c49_e_wr2\[\][^\n]*\n",
          r"^struct mx_therm \{.*?^\};\n",
          r"^static const u8 fg_cfg_regs\[\] = \{.*?^\};\n", r"^static const u8 fg_learn_regs\[\] = \{.*?^\};\n",
          r"^struct mx_snap \{.*?^\};\n", r"^struct mx_ro \{.*?^\};\n",
          r"^static const struct \{\n\tu8 reg, mask;.*?^\} c49_regs\[\] = .*?^\};\n",
          # integration-15 (1082c83e7): mx_otg_closed_check()'s once-per-boot flag
          r"^static bool mx_otg_closed_warned;\n")
PROBE00, PROBE06 = 0x15, 0x6c          # CHG, BUCK, WDTEN; CNFG_06 CHGPROT unlocked
# injections, per poll (bit mask); 1/2/4 also for the next AICL worker run ('J')
INJ_WFAIL, INJ_RBBAD, INJ_FBFAIL, INJ_USBC, INJ_SFAIL, INJ_OFFFAIL, INJ_RDFAIL = 1, 2, 4, 8, 16, 32, 64
INJ_ONFAIL = 128        # fix round 6: the poll's next CNFG_00 CHG-on write fails (G-CHG-RESTART)
# the boost's steps (int15 G-OTG)
OTG_SETUP, OTG_ON, OTG_OFF, OTG_RESTORE = 1, 2, 3, 4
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
UNBIND_ONS = {}         # sequence name -> CHG-on writes at its unbind
LASTSEQ = [None]        # the scenario being checked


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
typedef uint64_t u64; typedef int64_t s64; typedef int8_t s8; typedef int16_t s16;
#define BIT(n) (1U << (n))
#define max(a, b) ((a) > (b) ? (a) : (b))
#define min(a, b) ((a) < (b) ? (a) : (b))
#define min_t(t, a, b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define max_t(t, a, b) ((t)(a) > (t)(b) ? (t)(a) : (t)(b))
#define clamp(v, lo, hi) min(max(v, lo), hi)
#define clamp_t(t, v, lo, hi) ((t)clamp(v, lo, hi))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define BUILD_BUG_ON(x) ((void)0)
#define EPERM 1
#define EIO 5
#define container_of(ptr, type, member) ((type *)((char *)(ptr) - offsetof(type, member)))
static u64 div_u64(u64 a, unsigned int b) { return a / b; }
static s64 div_s64(s64 a, int b) { return a / b; }
struct device; struct i2c_client; struct power_supply;
struct iio_channel { int id; };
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
#if HAVE_R2
#define LATCHED() M.c49_latched
#define OFFR() M.c49_off_retry
#define RECOV() M.c49_recovered
#define RECN() M.c49_recov_n
#else
#define LATCHED() M.c49_unsafe
#define OFFR() 0
#define RECOV() 0
#define RECN() 0
#endif
#if HAVE_R3
#define PEND() M.c00_pending
#else
#define PEND() 0
#endif
static struct mx_ro M;
static struct i2c_adapter ADAP;
static struct wakeup_source WS;
static struct iio_channel ICH[3] = { { 0 }, { 1 }, { 2 } };
static s32 TADC[2] = { 0, 2000 }, TTMP[2] = { -300, 1700 };	/* raw = temp + 300 */
static u8 chg[256];
static u64 g_now;
/* the world */
static int w_class, w_bc, w_cc0, w_pd1, w_vbyp, w_cap, w_dtls, collapse;
static int w_tb, w_tc, w_tu, w_v, w_capa, w_iavg, w_lcd, w_siop, w_bi = 1;
static int usbc_fail, fg_fail, off_fail, rd49_fail;
static int on_fail;		/* fix round 6: the next CNFG_00 CHG-on write fails (INJ_ONFAIL) */
static unsigned long rfail_ppm, wfail_ppm, rng_state;
static int inj_wfail, inj_rbbad, inj_fbfail, inj_rdfail, j_inj;
static int wr_failed, fb_hit, rd_failed;
static int rd_any;		/* reads that failed in this run */
static int chgon_cls = -1;	/* the input class at a CNFG_00 CHG 0 -> 1 write in this run */
/* fix round 4 (Sol R4-S11): every CHG-on write of a run: CNFG_09/02/04, the input, chg-49 unsafe */
#define MAXON 8
static int on_n, on_r09[MAXON], on_r02[MAXON], on_r04[MAXON], on_cls[MAXON], on_uns[MAXON], on_vb[MAXON];
static void print_ons(void)
{
	int i;

	printf("|");
	for (i = 0; i < on_n && i < MAXON; i++)
		printf("%d,%d,%d,%d,%d,%d;", on_r09[i], on_r02[i], on_r04[i], on_cls[i], on_uns[i], on_vb[i]);
	printf("\n");
}
/* fix round 4 (Sol R4-S12): the managed registers the worker read successfully (02 03 04 09) */
static int rd_ok;
static unsigned long fails0;	/* c49_fails at the start of the run: a fallback ran since */
static int viol, kbad, kicks_now;
static int k09, k02, k03, k04;
static bool wd_exp;
static u64 wd_t;
static long aicl_due = -1;
static unsigned long nwr49;
static int ws_held;
/*
 * the shared CHG_CNFG lock (CNFG_00, CNFG_02), held by the battery driver:
 * nesting or an unheld release (64), a CNFG_02 write or a chg-49 CNFG_00
 * write (LOCK_ALL: every CNFG_00 write) without it (128)
 */
static int cnfg00_locked;
/* the USB-C boost (int15 G-OTG): its RMWs under the same lock */
static int otg_want = -1;	/* OTG_ILIM bits it set (-1: none) */
static int otg_saved;
static int q_act, q_reg, q_n, q_defer;	/* preempt at the battery's q_n-th read of q_reg */
static int z_n;			/* the input gone right after the z_n-th PD_STATUS1 read (the sample's last) */
static int y_reg, y_val, y_n;		/* a register changed right after the battery's y_n-th read */
static int l_act, l_val, l_wr;	/* mid-RMW holding the lock, read l_val; the battery wrote it since */
static u8 otg_reg(int act) { return act == 1 || act == 4 ? 0xb9 : 0xb7; }
static u8 otg_val(int act, u8 v)
{
	switch (act) {
	case 1: return (v & 0x3f) | 0x40;		/* OTG_ILIM 900 mA */
	case 4: return (v & 0x3f) | (u8)otg_saved;	/* the saved OTG_ILIM back */
	case 2: return v | 0x0a;			/* OTG|BOOST on */
	default: return v & ~0x0a;			/* off */
	}
}
static void otg_done(int act, u8 v)
{
	if (act == 1)
		otg_saved = v & 0xc0;
	chg[otg_reg(act)] = otg_val(act, v);
	if (act == 1)
		otg_want = 0x40;
	else if (act == 4)
		otg_want = -1;
}
static void otg_run(int act) { otg_done(act, chg[otg_reg(act)]); }
static void otg_l_finish(void)
{
	u8 r = otg_reg(l_act);

	/* the battery changed its own field under the boost's lock: one update is lost */
	if (l_wr && r == 0xb9 && ((chg[r] ^ l_val) & 0x3f))
		viol |= 512;
	if (l_wr && r == 0xb7 && ((chg[r] ^ l_val) & 0x01))
		viol |= 512;
	otg_done(l_act, (u8)l_val);
	l_act = 0;
}
static void exynos9810_max77705_chg_cnfg00_lock(void)
{
	if (cnfg00_locked)
		viol |= 64;
	if (l_act)
		otg_l_finish();		/* the battery blocks until the boost's RMW is done */
	cnfg00_locked = 1;
}
static void exynos9810_max77705_chg_cnfg00_unlock(void)
{
	if (!cnfg00_locked)
		viol |= 64;
	cnfg00_locked = 0;
	if (q_defer) {
		int a = q_defer;

		q_defer = 0;
		otg_run(a);		/* it was blocked on the lock */
	}
}
#define ktime_get_boottime() ((s64)0)
#define ktime_to_ms(x) (g_now + (u64)(x))
#if C49_DEBUG
#define dev_err(d, ...) (fprintf(stderr, "%llu ", (unsigned long long)g_now), fprintf(stderr, __VA_ARGS__))
#else
#define dev_err(d, ...) ((void)(d))
#endif
#define dev_info(d, ...) dev_err(d, __VA_ARGS__)
#define dev_warn(d, ...) dev_err(d, __VA_ARGS__)
#define dev_warn_ratelimited(d, ...) dev_err(d, __VA_ARGS__)
#define power_supply_changed(p) ((void)(p))
#define mutex_lock(l) ((void)(l))
#define mutex_unlock(l) ((void)(l))
#define msecs_to_jiffies(x) (x)
static int system_power_efficient_wq;
/* the kernel's: a pending item keeps its deadline */
static bool queue_delayed_work(int wq, struct delayed_work *dw, unsigned long d)
{
	(void)wq;
	if (dw != &M.aicl || aicl_due >= 0)
		return false;
	aicl_due = (long)(g_now + d);
	return true;
}
static void __pm_stay_awake(struct wakeup_source *ws) { (void)ws; ws_held = 1; }
static void __pm_relax(struct wakeup_source *ws) { (void)ws; ws_held = 0; }
static int exynos9810_display_is_on(void) { return -19; }
static void mx_pmic_id_refresh(struct mx_ro *m) { (void)m; }
/* integration-15's G-OTG state for its closed-gate warning: armed (the boost is modelled) */
static int exynos9810_max77705_otg_gate_state(void) { return 1; }
/* capacity calc type 0 here: never called */
static void mx_dynamic_scale(struct mx_ro *m, int capacity, int rawsoc_cp) { (void)m; (void)capacity; (void)rawsoc_cp; abort(); }
static int mx_scaled_capacity(struct mx_ro *m, struct mx_snap *s, int raw) { (void)m; (void)s; (void)raw; abort(); }
static int iio_read_channel_raw(struct iio_channel *ch, int *v)
{
	*v = (ch->id == 0 ? w_tb : ch->id == 1 ? w_tc : w_tu) + 300;
	return 0;
}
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
	case 0xb4:	/* DETAILS_01: BAT_DTLS (3 ok, 2 dead: 'bi 0'), CHG_DTLS */
		if (!w_class)
			dt = 0x8;
		else if (!(chg[0xb7] & 1))
			dt = 0x8;
		else if (wd_exp)
			dt = 0xb;
		else
			dt = w_dtls;
		return ((w_bi == 0 ? 2 : 3) << 4) | dt;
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
/* the fuel gauge (fg_resistor 2): words exact for these values */
static u16 fg_read(u8 reg)
{
	switch (reg) {
	case FG_STATUS: return w_bi == 2 ? FG_STATUS_BST : 0;	/* 'bi 2': battery absent */
	case FG_VCELL: case FG_AVGVCELL: case FG_VFOCV: return (u16)(w_v * 64 / 5);
	case FG_CURRENT: case FG_AVGCURRENT: return (u16)(s16)(w_iavg * 16 / 5);
	case FG_TEMP: return 0x1900;
	case FG_REPSOC: case FG_VFSOC: return (u16)(w_capa << 8);
	case FG_VBYP: return w_class == 1 ? (u16)((u64)w_vbyp * 1000000 / 427246 + 1) : 0;
	default: return 0x1234;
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
	u8 old, nv, own02;

	(void)a; (void)flags; (void)size;
	if (rw == I2C_SMBUS_READ) {
		if (rfail_ppm && rnd() < rfail_ppm) {
			rd_failed++;
			rd_any++;
			return -EIO;
		}
		if (addr == 0x25 && usbc_fail)
			return -EIO;
		if (addr == 0x36) {
			if (fg_fail)
				return -EIO;
			d->word = fg_read(cmd);
			return 0;
		}
		if (addr == 0x69 && rd49_fail && is49(cmd)) {
			rd_any++;
			return -EIO;
		}
		d->byte = addr == 0x69 ? chg_read(cmd) : addr == 0x25 ? usbc_read(cmd) : 0;
		d->word = d->byte;
		if (addr == 0x69)
			rd_ok |= cmd == 0xb9 ? 1 : cmd == 0xba ? 2 : cmd == 0xbb ? 4 : cmd == 0xc0 ? 8 : 0;
		if (addr == 0x25 && z_n && cmd == 0x0d && --z_n <= 0) {
			w_class = 0; w_bc = w_cc0 = w_pd1 = 0;	/* an unplug after this read */
			z_n = 0;
		}
		if (addr == 0x69 && y_reg && cmd == y_reg && --y_n <= 0) {
			chg[cmd] = cmd == 0xb9 && otg_want >= 0 ? (y_val & 0x3f) | otg_want : y_val;
			y_reg = 0;
		}
		/* the boost preempts right after this read (CNFG_00: chg-49's own reads only) */
		if (addr == 0x69 && q_act && cmd == q_reg && (cmd != 0xb7 || LOCK_ALL || M.c49_unsafe) &&
		    --q_n <= 0) {
			if (cnfg00_locked)
				q_defer = q_act;
			else
				otg_run(q_act);
			q_act = 0;
		}
		return 0;
	}
	nv = d->byte;
	if (addr != 0x69) { viol |= 1; return -EIO; }
	old = chg[cmd];
	switch (cmd) {
	case 0xb7:
		if ((old ^ nv) & ~0x01) viol |= 2;
		if (!cnfg00_locked && (LOCK_ALL || M.c49_unsafe)) viol |= 128;
		if (off_fail && M.c49_unsafe)
			return -EIO;
		break;
	case 0xbd: if ((old ^ nv) & ~0x03) viol |= 4; break;
	case 0xb9:
		if ((old ^ nv) & 0xc0) viol |= 256;
		if (!cnfg00_locked && !NO02LOCK) viol |= 128;
		break;
	case 0xba: if ((old ^ nv) & ~0x07) viol |= 8; break;
	case 0xc0: if ((old ^ nv) & ~0x7f) viol |= 8; break;
	case 0xbb:
		if (((old ^ nv) & ~0x3f) || ((nv & 0x3f) != 0x13 && (nv & 0x3f) != 0x03))
			viol |= 16;
		break;
	default: viol |= 32; return -EIO;
	}
	if (l_act && otg_reg(l_act) == cmd) {
		l_wr = 1;
		if (!cnfg00_locked)
			viol |= 128;
	}
	if (is49(cmd)) {
		nwr49++;
		if (M.c49_dead && inj_fbfail) {
			if (M.c49_fails != fails0)
				fb_hit = 1;	/* a write of the fallback (or after it) */
			wr_failed = 1;
			return -EIO;
		}
		if (wfail_ppm && rnd() < wfail_ppm) { wr_failed = 1; return -EIO; }
		if (inj_wfail) { inj_wfail = 0; wr_failed = 1; return -EIO; }
		if (inj_rbbad) { inj_rbbad = 0; wr_failed = 1; chg[cmd] = nv ^ 0x01; return 0; }
		if (inj_rdfail) { inj_rdfail = 0; wr_failed = 1; rd49_fail = 1; }
	}
	if (cmd == 0xbd && (nv & 3) == 1) {
		/* I5: the kick, in a verified safe state only (CNFG_02: the bits chg-49 owns) */
		const u8 *p = M.chg_cfg0;

		own02 = 0x3f;	/* OTG_ILIM is the boost's, never a charging value */
		kicks_now++;
		wd_t = g_now;
		if (M.c49_unsafe) kbad |= 1;
		if (M.c49_cur_en) {
			if (((chg[0xb9] ^ M.c49_exp02) & own02) || chg[0xba] != M.c49_exp03 ||
			    chg[0xc0] != M.c49_exp09)
				kbad |= 2;
		} else if (((chg[0xb9] ^ p[2]) & own02) ||
			   (M.c49_cv_en && (chg[0xba] != p[3] || chg[0xc0] != p[9]))) {
			kbad |= 4;
		}
		if (M.c49_cv_en) {
			if (chg[0xbb] != M.c49_exp04) kbad |= 2;
		} else if (chg[0xbb] != p[4]) {
			kbad |= 4;
		}
		/* the battery's bits (OTG|BOOST are the boost's: it may come on after the sample) */
		if ((chg[0xb7] ^ p[0]) & ~0x0a) kbad |= 8;
		/* the registers a chg-49 gate manages (closed: int14's kick check, CNFG_02/04 above) */
		if ((M.c49_cur_en && (((chg[0xba] ^ p[3]) & ~0x07) || ((chg[0xc0] ^ p[9]) & ~0x7f))) ||
		    (M.c49_cv_en && ((chg[0xbb] ^ p[4]) & ~0x3f)))
			kbad |= 16;
		k09 = chg[0xc0]; k02 = chg[0xb9]; k03 = chg[0xba]; k04 = chg[0xbb];
	}
	if (cmd == 0xb7 && on_fail && !(old & 1) && (nv & 1)) {
		on_fail = 0;		/* fix round 6: an injected CHG-on write failure */
		return -EIO;
	}
	if (cmd == 0xb7 && !(old & 1) && (nv & 1)) {
		wd_exp = false;
		wd_t = g_now;
		chgon_cls = w_class;
		if (on_n < MAXON) {
			on_r09[on_n] = chg[0xc0]; on_r02[on_n] = chg[0xb9]; on_r04[on_n] = chg[0xbb];
			on_cls[on_n] = w_class; on_uns[on_n] = M.c49_unsafe; on_vb[on_n] = !!(w_bc & 0x80);
		}
		on_n++;
	}
	chg[cmd] = nv;
	return 0;
}
/* the end of a battery run: locks released, the boost's pending steps done */
static void end_run(void)
{
	if (cnfg00_locked) { viol |= 64; cnfg00_locked = 0; }
	if (q_defer) { viol |= 64; q_defer = 0; }
	if (q_act) { otg_run(q_act); q_act = 0; }	/* it gets the lock now */
	if (l_act) otg_l_finish();
	if (otg_want >= 0 && (chg[0xb9] & 0xc0) != otg_want)
		viol |= 256;
	rd49_fail = 0;
	y_reg = 0;
	if (z_n) {
		w_class = 0; w_bc = w_cc0 = w_pd1 = 0;
		z_n = 0;
	}
}
"""

HARNESS_MAIN = r"""
static void run_aicl_until(u64 t)
{
	while (aicl_due >= 0 && (u64)aicl_due <= t) {
		u8 b09 = chg[0xc0], b02 = chg[0xb9], b03 = chg[0xba], b04 = chg[0xbb];

		g_now = (u64)aicl_due;
		aicl_due = -1;
		wd_tick();
		viol = 0;
		wr_failed = fb_hit = rd_any = rd_ok = 0;
		fails0 = M.c49_fails;
		inj_wfail = !!(j_inj & 1); inj_rbbad = !!(j_inj & 2); inj_fbfail = !!(j_inj & 4);
		inj_rdfail = !!(j_inj & 64);
		j_inj = 0;
		mx_aicl_work(&M.aicl.work);
		end_run();
		inj_wfail = inj_rbbad = inj_fbfail = inj_rdfail = 0;
		printf("A %llu %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d\n", (unsigned long long)g_now,
		       b09, chg[0xc0], b02, chg[0xb9], b03, chg[0xba], b04, chg[0xbb], M.c49_dead, M.c49_unsafe,
		       LATCHED(), OFFR(), viol, chg[0xb7], wr_failed, fb_hit, w_class, rd_any, rd_ok);
	}
}

int main(void)
{
	char op[4];

	while (scanf("%3s", op) == 1) {
		if (op[0] == 'S') {
			int cur, hv, cv, p09, p02, p03, p04, p00, i;
			unsigned long seed;

			if (scanf("%d %d %d %d %d %d %d %lu %d %lu %d", &cur, &hv, &cv, &p09, &p02, &p03, &p04,
				  &rfail_ppm, &collapse, &seed, &p00) != 11)
				return 1;
			memset(&M, 0, sizeof(M));
			memset(chg, 0, sizeof(chg));
			chg[0xb7] = p00; chg[0xbd] = """ + str(PROBE06) + r""";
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
			M.fg_resistor = 2;
			M.adc_check_count = 3;
			for (i = 0; i < THERM_NUM; i++) {
				M.therm[i].ch = &ICH[i];
				M.therm[i].n = 2;
				M.therm[i].adc = TADC;
				M.therm[i].temp = TTMP;
			}
			rng_state = seed;
			w_class = 0; w_cap = 0; w_bi = 1; wd_exp = false; wd_t = 0; g_now = 0; aicl_due = -1;
			wfail_ppm = 0; usbc_fail = fg_fail = off_fail = rd49_fail = 0; j_inj = 0;
			otg_want = -1; otg_saved = 0; q_act = q_defer = l_act = 0; y_reg = 0; z_n = 0;
#if HAVE_R3
			mx_c00_ref_init(&M);	/* as the probe */
#endif
			mx_chg49_arm(&M);
			printf("S %d %d %d\n", M.c49_cur_en, M.c49_hv_en, M.c49_cv_en);
		} else if (op[0] == 'W') {
			unsigned long long t;
			int n[16], c;

			/* Sol R2-S6: parsed into temporaries; the work due up to t runs in the old world */
			if (scanf("%llu %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d", &t, &n[0], &n[1],
				  &n[2], &n[3], &n[4], &n[5], &n[6], &n[7], &n[8], &n[9], &n[10], &n[11], &n[12],
				  &n[13], &n[14], &c) != 17)
				return 1;
			run_aicl_until(t);
			w_class = n[0]; w_bc = n[1]; w_cc0 = n[2]; w_pd1 = n[3]; w_vbyp = n[4]; w_cap = n[5];
			w_tb = n[6]; w_tc = n[7]; w_tu = n[8]; w_v = n[9]; w_capa = n[10]; w_dtls = n[11];
			w_iavg = n[12]; w_lcd = n[13]; w_siop = n[14]; collapse = c;
			g_now = t;
			if (!w_class) {
				wd_exp = false;
				wd_t = g_now;
			}
			wd_tick();
		} else if (op[0] == 'P') {
			unsigned long long t;
			int inj, bi, b09, b02, b03, b04, b00, sret;
			u64 ot;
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
			inj_rdfail = !!(inj & """ + str(INJ_RDFAIL) + r""");
			usbc_fail = !!(inj & """ + str(INJ_USBC) + r""");
			fg_fail = !!(inj & """ + str(INJ_SFAIL) + r""");
			off_fail = !!(inj & """ + str(INJ_OFFFAIL) + r""");
			on_fail = !!(inj & """ + str(INJ_ONFAIL) + r""");
			w_bi = bi;
			b09 = chg[0xc0]; b02 = chg[0xb9]; b03 = chg[0xba]; b04 = chg[0xbb]; b00 = chg[0xb7];
			viol = kbad = kicks_now = 0;
			wr_failed = fb_hit = 0;
			chgon_cls = -1;
			on_n = 0;
			fails0 = M.c49_fails;
			k09 = k02 = k03 = k04 = -1;
			nwr49 = 0;
			M.siop = w_siop;
			M.t49_disp = (s8)w_lcd;
			/* the real path: mx_update() -> mx_sample() -> mx_kick_supervise() */
			ot = M.snap.t_ms;
			M.snap.t_ms = ~0ULL;
			mx_update(&M, true);
			sret = M.snap.t_ms == ~0ULL;
			if (sret)
				M.snap.t_ms = ot;
			s = M.snap;
			end_run();
			why = M.kicking ? NULL : M.kick_why;
			inj_wfail = inj_rbbad = inj_fbfail = inj_rdfail = usbc_fail = fg_fail = off_fail = on_fail = 0;
			printf("P %llu %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %llu %lu %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d|%s",
			       t, kicks_now > 0, kbad, viol, chg[0xc0], chg[0xb9], chg[0xba], chg[0xbb], chg[0xb7],
			       b09, b02, b03, b04, M.c49_dead, M.c49_unsafe, k09, k02, k03, k04,
			       sret ? -1 : s.cable, sret ? -1 : DTLS00_CHGIN(s.dtls0), sret ? -1 : DTLS01_CHG(s.dtls1),
			       (unsigned long long)M.t49_expired_ms, nwr49, M.c49_aicl_ma, sret != 0,
			       M.c49_tgt.type, wd_exp, ws_held, LATCHED(), OFFR(), RECOV(), RECN(),
			       sret ? -1 : s.capacity, otg_want, wr_failed, fb_hit, sret ? -1 : s.cnfg00,
			       M.t49_cv_drop, b00, w_class, PEND(), chgon_cls, M.kick_dead, why ? why : "-");
			print_ons();
		} else if (op[0] == 'X') {
			unsigned long long t;
			int reg, val;

			if (scanf("%llu %d %d", &t, &reg, &val) != 3)
				return 1;
			run_aicl_until(t);
			g_now = t;
			/* behind the driver's back (reg | 0x100: also after a fallback) */
			if ((reg & 0x100) || (!M.c49_dead && !M.c49_unsafe)) {
				/* while the boost has OTG_ILIM set: the battery's bits only */
				if ((reg & 0xff) == 0xb9 && otg_want >= 0)
					val = (val & 0x3f) | otg_want;
				chg[reg & 0xff] = val;
				if (l_act && otg_reg(l_act) == (reg & 0xff))
					l_val = val;
			}
		} else if (op[0] == 'O' || op[0] == 'Q' || op[0] == 'L') {
			unsigned long long t;
			int act, n;

			if (scanf("%llu %d %d", &t, &act, &n) != 3)
				return 1;
			run_aicl_until(t);
			g_now = t;
			if (op[0] == 'O') {
				otg_run(act);
			} else if (op[0] == 'Q') {
				q_act = act; q_reg = otg_reg(act); q_n = n;
			} else {
				l_act = act; l_val = chg[otg_reg(act)]; l_wr = 0;
			}
		} else if (op[0] == 'K') {
			unsigned long long t;

			if (scanf("%llu", &t) != 1)
				return 1;
			run_aicl_until(t);
			g_now = t;
			/* a permanent kick fault, as mx_kick_send() leaves it (CNFG_06 changed) */
			M.kick_dead = true;
			M.kick_why = "CNFG_06 bits 7:2 changed since probe";
		} else if (op[0] == 'Z') {
			unsigned long long t;
			int n;

			if (scanf("%llu %d", &t, &n) != 2)
				return 1;
			run_aicl_until(t);
			g_now = t;
			z_n = n;
		} else if (op[0] == 'Y') {
			unsigned long long t;
			int reg, val, n;

			if (scanf("%llu %d %d %d", &t, &reg, &val, &n) != 4)
				return 1;
			run_aicl_until(t);
			g_now = t;
			y_reg = reg; y_val = val; y_n = n;
		} else if (op[0] == 'F') {
			unsigned long long t;
			unsigned long r, w;

			if (scanf("%llu %lu %lu", &t, &r, &w) != 3)
				return 1;
			run_aicl_until(t);
			g_now = t;
			rfail_ppm = r;
			wfail_ppm = w;
		} else if (op[0] == 'J') {
			unsigned long long t;
			int inj;

			if (scanf("%llu %d", &t, &inj) != 2)
				return 1;
			run_aicl_until(t);
			g_now = t;
			j_inj = inj;
		} else if (op[0] == 'U') {
			unsigned long long t;
			int b04;

			if (scanf("%llu", &t) != 1)
				return 1;
			run_aicl_until(t);
			g_now = t;
			b04 = chg[0xbb];
			viol = 0;
			wr_failed = fb_hit = rd_failed = 0;
			on_n = 0;
			M.stopping = true;
			mx_chg_restart_unbind(&M);
			mx_chg49_unbind(&M);
			end_run();
			aicl_due = -1;
			printf("U %d %d %d %d %d %d %d %d %d %d", chg[0xc0], chg[0xb9], chg[0xbb], b04, chg[0xb7],
			       viol, M.c49_unsafe, M.c49_dead, wr_failed || rd_failed >= 3, M.kick_dead);
			print_ons();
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
    have_r2 = "c49_latched" in text
    have_r3 = "mx_c00_ref_init" in text
    # C49_NO02LOCK (diagnostics on a pre-round-2 driver only): no shared lock required on CNFG_02
    c = (HARNESS_HEAD + "#define LOCK_ALL %d\n#define HAVE_R2 %d\n#define HAVE_R3 %d\n#define C49_DEBUG %d\n"
         "#define NO02LOCK %d\n" % (lock_all, have_r2, have_r3, bool(os.environ.get("C49_DEBUG")),
                                   bool(os.environ.get("C49_NO02LOCK"))) +
         defines(text) +
         "\n" + "".join(blocks) + HARNESS_STUBS + body + HARNESS_MAIN)
    cf = os.path.join(tmp, "c49.c")
    open(cf, "w").write(c)
    exe = os.path.join(tmp, "c49")
    r = subprocess.run(["cc", "-O1", "-w", "-o", exe, cf], capture_output=True, text=True)
    if r.returncode:
        sys.exit("chg49-test: build failed\n" + r.stderr[:6000])
    return exe, lock_all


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
    """the conservative values: <= probe, <= 425 mA input, <= 500 mA charging (topoff <= 200 mA)"""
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
                 seed=1, clean=True, probe00=PROBE00):
        self.name, self.cur, self.hv, self.cv = name, cur, hv, cv
        self.probe, self.rfail, self.collapse, self.seed = probe, rfail, collapse, seed
        self.probe00 = probe00
        if probe00 & 0x0a:
            self.clean = clean = False
        self.clean = clean and not collapse and not rfail
        self.fault = bool(rfail)    # I10: a fault source exists
        self.ev = []        # ('W', t, world) ('P', t, inj, bi) ('X', t, reg, val) ('U', t) ...

    def world(self, t, **w):
        self.ev.append(("W", t, w))
        if w.get("cap"):
            self.clean = False

    def corrupt(self, t, reg, val, force=False):
        self.ev.append(("X", t, reg | (0x100 if force else 0), val))
        self.clean = False
        self.fault = True

    def poll(self, t, inj=0, bi=1):
        self.ev.append(("P", t, inj, bi))
        if inj:
            self.clean = False
            self.fault = True

    def otg(self, t, op, act, n=0):
        """the boost: op 'O' now, 'Q' preempting at the n-th read, 'L' holding the lock"""
        self.ev.append((op, t, act, n))
        self.clean = False

    def fails(self, t, rppm, wppm):
        self.ev.append(("F", t, rppm, wppm))
        self.clean = False
        self.fault = self.fault or bool(rppm or wppm)

    def kick_fault(self, t):
        """a permanent kick fault from t on (CNFG_06 changed: kick_dead)"""
        self.ev.append(("K", t))
        self.clean = False
        self.fault = True

    def unplug_mid(self, t_poll, n):
        """the input goes away right after the n-th sample's last read (PD_STATUS1) from t_poll on"""
        self.ev.append(("Z", t_poll - 1, n))
        self.ev.append(("WZ", t_poll, dict(kind=K_NONE)))
        self.clean = False

    def rogue(self, t, reg, val, n):
        """a register changed right after the battery's n-th read of it in the next run"""
        self.ev.append(("Y", t, reg, val, n))
        self.clean = False
        self.fault = True

    def wjob(self, t, inj):
        self.ev.append(("J", t, inj))
        self.clean = False
        self.fault = True

    def unbind(self, t):
        self.ev.append(("U", t))


DEFW = dict(kind=K_SDP, cap=0, tb=300, tc=300, tu=300, v=3900, capa=60, dtls=1, iavg=300, lcd=0, siop=100)


def wline(t, w, collapse):
    cls, bc, cc0, pd1, vbyp = KIND[w["kind"]]
    return "W %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d" % (
        t, cls, bc, cc0, pd1, vbyp, w["cap"], w["tb"], w["tc"], w["tu"], w["v"], w["capa"], w["dtls"],
        w["iavg"], w["lcd"], w["siop"], collapse)


def run(exe, seqs, lock_all=False):
    lines = []
    for q in seqs:
        q.ev.sort(key=lambda e: e[1])       # stable: same-time events keep their order
        lines.append("S %d %d %d %d %d %d %d %d %d %d %d" % (q.cur, q.hv, q.cv, q.probe[0], q.probe[1],
                                                          q.probe[2], q.probe[3], q.rfail, q.collapse, q.seed,
                                                          q.probe00))
        w = dict(DEFW)
        for e in q.ev:
            if e[0] == "W":
                w.update(e[2])
                lines.append(wline(e[1], w, q.collapse))
            elif e[0] == "P":
                lines.append("P %d %d %d" % (e[1], e[2], e[3]))
            elif e[0] == "X":
                lines.append("X %d %d %d" % (e[1], e[2], e[3]))
            elif e[0] in "OQL":
                lines.append("%s %d %d %d" % e)
            elif e[0] == "F":
                lines.append("F %d %d %d" % (e[1], e[2], e[3]))
            elif e[0] == "Y":
                lines.append("Y %d %d %d %d" % (e[1], e[2], e[3], e[4]))
            elif e[0] == "K":
                lines.append("K %d" % e[1])
            elif e[0] == "Z":
                lines.append("Z %d %d" % (e[1], e[2]))
            elif e[0] == "WZ":
                w.update(e[2])          # the C side changed the world itself
            elif e[0] == "J":
                lines.append("J %d %d" % (e[1], e[2]))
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


VIOL = ((1, "a write outside the charger"), (2, "a CNFG_00 bit other than CHG"), (4, "CNFG_06 outside WDTCLR"),
        (8, "outside a chg-49 field"), (16, "CNFG_04 not 4350/4150 mV"), (32, "an unknown register"),
        (64, "shared lock nesting/unheld release/held at the end"),
        (128, "CNFG_02 or chg-49 CNFG_00 written without the shared lock"),
        (256, "CNFG_02 OTG_ILIM (the boost's) changed or lost"),
        (512, "chg-49's field changed under the boost's lock (lost update)"))


def vtext(v):
    return "viol %x: %s" % (v, "; ".join(t for b, t in VIOL if v & b))


def check_seq(q, armed, recs):
    """the invariants I1-I10 and, on clean sequences, 4.9 parity. Returns
    (bad list, per-poll records, per-worker records)"""
    cur, hv, cv = armed
    p09, p02, p03, p04 = q.probe
    cons = cons_codes(p09, p02)
    b = Sec49(True)
    c = Cur49()
    th = TempHealth()
    bad, polls, arecs = [], [], []
    # the world after every 'W' (q.ev is sorted); 'X' times
    wt, wv = [], []
    xt = [e[1] for e in q.ev if e[0] in "XY"]
    xev = [(e[1], e[2] & 0xff) for e in q.ev if e[0] in "XY"]
    cw = dict(DEFW)
    for e in q.ev:
        if e[0] in ("W", "WZ"):
            cw = dict(cw, **e[2])
            wt.append(e[1])
            wv.append(cw)

    def world_at(t, strict):
        i = bisect.bisect_left(wt, t) if strict else bisect.bisect_right(wt, t)
        return wv[i - 1] if i else dict(DEFW)

    pevs = [e for e in q.ev if e[0] == "P"]
    # polls with an unplug right after the sample's last read (unplug_mid): the world at t
    # is already unplugged, the sample saw the world before it
    wz_t = set(e[1] for e in q.ev if e[0] == "WZ")
    ref00 = ((q.probe00 & ~0x0a) | 1) if q.probe00 & 0x0a else q.probe00
    hv_samples = 0
    st = dict(uns=0, latched=0, dead=0, rec=0, kdead=0)
    poll_s = None
    pi = 0
    prev_in, prev_cc = ilim_ma(p09), cc_ma(p02)
    clean = q.clean
    last_t, last_cap, last_fv, last_typ = None, None, False, None
    last_auth, last_unplug = False, False
    for r in recs:
        if r.startswith("A"):
            f = [int(x) for x in r.split()[1:]]
            (t, b09, a09, b02, a02, b03, a03, b04, a04, dead, uns, latched, offr, viol, r00, wrf, fbh,
             wcls, rdf, rdok) = f
            arecs.append(dict(t=t, b09=b09, a09=a09, a02=a02, dead=dead, uns=uns, latched=latched,
                              r00=r00, wcls=wcls))
            if viol:
                bad.append((t, "I1 AICL worker: " + vtext(viol)))
            for nm, a_, z_, mk in (("input", b09, a09, 0x7f), ("charging", b02, a02, 0x3f),
                                   ("topoff", b03, a03, 0x07), ("CV", b04, a04, 0x3f)):
                if (z_ & mk) > (a_ & mk):
                    bad.append((t, "I4 the AICL worker raised the %s %02x -> %02x" % (nm, a_, z_)))
            if cur and dead and not uns and ((a09 & 0x7f) > cons[0] or (a02 & 0x3f) > cons[1]):
                bad.append((t, "I8 after a fallback in the worker: %02x/%02x above the conservative values" %
                            (a09, a02)))
            if a09 < b09 and ilim_ma(a09) < 300 and not dead and not wrf:
                bad.append((t, "I4 the AICL worker went below 4.9's 300 mA floor: %02x -> %02x" % (b09, a09)))
            if a09 < b09 and not dead and not uns and last_t is not None and \
                    (last_typ not in (T_USB, T_CDP, T_TA, T_TIMEOUT) or KIND[world_at(t, True)["kind"]][0] != 1):
                bad.append((t, "I4 an AICL step on a %s input (world class %d; 4.9 runs AICL on wired 5 V types only)" %
                            (last_typ, KIND[world_at(t, True)["kind"]][0])))
            if wrf and not (dead or uns):
                bad.append((t, "I9 the worker ignored a failed write"))
            if fbh and not uns:
                bad.append((t, "I9 the worker's fallback write failed, no safety stop"))
            if not q.fault and (dead or uns):
                bad.append((t, "I10 a fallback/safety stop in the worker without a fault"))
            if uns and not st["uns"] and (r00 & 1) and not offr:
                bad.append((t, "I6 the worker's safety stop left CNFG_00 CHG set"))
            # I2/I3 after every run, on the last sampled poll's policy and caps. fix round 4
            # (Sol R4-S12): exempt only when a register these limits read (CNFG_02, CNFG_04,
            # CNFG_09) was changed behind the driver since that poll and this run could not
            # verify it: CNFG_02/04 not read successfully (the worker compares each one right
            # after its read), CNFG_09 not read or not acted on (the worker compares it only
            # after its input checks: verified when this run stepped it or fell back)
            ver = {0xb9: bool(rdok & 1), 0xbb: bool(rdok & 4),
                   0xc0: bool(rdok & 8) and (a09 != b09 or (dead and not st["dead"]))}
            # fix round 5 (Sol R5-S2): each limit exempted only for its own register (the input
            # cap: CNFG_09; the charging-current cap: CNFG_02; the swelling CV: CNFG_04)
            unver = set(x[1] for x in xev if last_t is not None and last_t < x[0] < t and x[1] in ver and
                        not ver[x[1]])
            if last_t is not None and not uns:
                if last_cap and 0xc0 not in unver and ilim_ma(a09) > last_cap[0]:
                    bad.append((t, "I2 after the worker: input %d mA above 4.9's cap %d" %
                                (ilim_ma(a09), last_cap[0])))
                if last_cap and 0xb9 not in unver and cc_ma(a02) > last_cap[1]:
                    bad.append((t, "I2 after the worker: charging %d mA above 4.9's cap %d" %
                                (cc_ma(a02), last_cap[1])))
                if last_fv and 0xbb not in unver and (a04 & 0x3f) > 0x03:
                    bad.append((t, "I3 after the worker: CV %02x while 4.9's float voltage is 4150 mV" % a04))
            st.update(uns=uns, latched=latched, dead=dead)
            continue
        if r.startswith("U"):
            uhead, uons = r.split("|", 1)
            f = [int(x) for x in uhead.split()[1:]]
            u09, u02, u04, b04, u00, viol, uns, dead, wrf, ukd = f
            # I12 (fix rounds 4 to 6, Sol R4-S11, R5-S1/S3, R6-S1/S2): unbind's CHG-on
            # (G-CHG-RESTART's owed one) only when the last poll's kick check let 4.9 charge;
            # never after a chg-49 safety stop or with a permanent kick fault, both as the
            # driver holds them at the unbind itself (a fault after the last poll counts), and
            # no exception for an input that reads absent (4.9 clears CHG at remove/shutdown)
            uw = [[int(y) for y in x.split(",")] for x in uons.split(";") if x]
            nu = len(uw)
            UNBIND_ONS[q.name] = nu
            for w09, w02, w04, wcls_, wuns, wvb in uw:
                if wuns or uns or st["uns"] or ukd or not last_auth:
                    bad.append((0, "I12 CHG set at unbind without the restoration rule (unsafe %d, kick fault "
                                   "at the unbind %d, last poll authorized %d)" % (wuns or uns or st["uns"], ukd,
                                                                                 last_auth)))
            if viol:
                bad.append((0, "I1 unbind: " + vtext(viol)))
            # (a write that failed there: the values stay, logged; no poll follows)
            # (CNFG_09 bit 7 changed behind the driver: refused, as the fallback refuses it)
            if cur and not uns and not wrf and (((u09 & 0x7f) > cons[0] and not ((u09 ^ p09) & 0x80)) or
                                                (u02 & 0x3f) > cons[1]):
                bad.append((0, "I7 unbind left input/charging current above the conservative values: %02x/%02x" %
                            (u09, u02)))
            if (u04 & 0x3f) > (b04 & 0x3f):
                bad.append((0, "I7 unbind raised the CV %02x -> %02x" % (b04, u04)))
            continue
        head, why, pons = r.split("|", 2)
        ons = [[int(y) for y in x.split(",")] for x in pons.split(";") if x]
        f = [int(x) for x in head.split()[1:]]
        (t, kick, kbad, viol, r09, r02, r03, r04, r00, b09, b02, b03, b04, dead, uns, k09, k02, k03, k04,
         scable, schgin, sdtls, exp_ms, nw, daicl, sfail, ttype, wdexp, wsheld, latched, offr, rec, recn,
         scap, otgw, wrf, fbh, sc00, cvd, b00, wend, pend, chgon, kdead) = f
        ev = pevs[pi]
        pi += 1
        inj, bi = ev[2], ev[3]
        w = world_at(t, False)
        kind = w["kind"]
        cls = KIND[kind][0]
        if not sfail:
            # fix round 5: the 9 V the sample read (seed 59/71 random walks: an HV source pulled
            # right after the sample and attached again before the next one; the driver saw 9 V
            # on both samples, the count here had read the unplugged world)
            ks = world_at(t, True)["kind"] if t in wz_t and scable not in (CABLE_NONE, CABLE_WL) else kind
            hv_samples = min(hv_samples + 1, 2) if scable not in (CABLE_NONE, CABLE_WL) and KIND[ks][4] > 7500 else 0
        typ = type49(kind, hv_samples, hv, cur)
        if typ == T_HV and hv_samples < 2:
            typ = T_TA
        rp = rp49(kind, typ)
        b.siop = w["siop"]
        uns_prev, latched_prev, dead_prev, rec_prev = st["uns"], st["latched"], st["dead"], st["rec"]
        polls.append(dict(t=t, kick=kick, regs=(r09, r02, r03, r04, r00), why=why, nw=nw, dead=dead, uns=uns,
                          schgin=schgin, latched=latched, rec=rec, offr=offr, recn=recn))
        # I1, I5, I6, I9, I10
        if viol:
            bad.append((t, "I1 " + vtext(viol)))
        if kick and kbad:
            bad.append((t, "I5 kick in an unverified state (kbad %x: 1 unsafe, 2 not the verified value, "
                           "4 closed gate not at probe, 8 CNFG_00 not at probe, 16 a bit outside the "
                           "chg-49 fields not at probe)" % kbad))
        if kick and latched_prev:
            bad.append((t, "I6 a kick after the latch"))
        if kick and rec > rec_prev:
            bad.append((t, "I6 a kick in the poll that recovered"))
        if uns and not uns_prev and (r00 & 1) and not offr:
            bad.append((t, "I6 no safe state, but CNFG_00 CHG still set (charging not ended)"))
        if uns and not latched and not offr and (r00 & 1):
            bad.append((t, "I6 CNFG_00 CHG set while the recovery waits"))
        if wrf and not (dead or uns):
            bad.append((t, "I9 a failed write was ignored"))
        if fbh and not uns:
            bad.append((t, "I9 a fallback write failed, no safety stop"))
        if not q.fault and (dead or uns):
            bad.append((t, "I10 a fallback/safety stop without a fault (%s)" % why))
        if cur and dead and not uns:
            for nm, x9, x2 in (("after the poll", r09, r02), ("at the kick", k09, k02)):
                if x9 >= 0 and ((x9 & 0x7f) > cons[0] or (x2 & 0x3f) > cons[1]):
                    bad.append((t, "I8 %s, after a fallback: %02x/%02x above the conservative values" %
                                (nm, x9, x2)))
        st.update(uns=uns, latched=latched, dead=dead, rec=rec)
        # the 4.9 policy on what the driver sampled (skipped where the driver skips it)
        present = bi != 2
        if not sfail:
            prev_in = 500 if scable == CABLE_WL else ilim_ma(b09)
            prev_cc = cc_ma(b02)
            # mx_sample(): the temperature health (and its hysteresis) only when
            # the charger reports no battery DEAD (BAT_DTLS 2, 'bi 0') and no
            # input undervoltage with the charger on
            uvh = scable not in (CABLE_NONE, CABLE_WL) and schgin <= 1 and (sdtls & 8) and \
                (sc00 & 4) and (sc00 & 1)
            if bi == 0 or uvh:
                bi = False
            else:
                hok = th.step(w["tb"])
                bi = bi == 1 and hok
        else:
            bi = False
        if sfail or latched_prev or kdead:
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
                        sdtls, w["iavg"], scap, w["lcd"], vbus=3 if scable == CABLE_WL else schgin,
                        present=present, chg_on=bool((sc00 & 4) and (sc00 & 1)))
            allow49 = r_ is not None and b.health == "GOOD" and b.status != "NOT_CHARGING" and \
                (not b.charging_block or (b.charging_mode == "NONE" and not b.swelling_mode and not b.gate))
        if os.environ.get("C49_TRACE") == q.name:
            print("T %d tb %d v %d bi %s pres %d cable %d chgin %d dtls %d | st %s h %s sw %s blk %s mode %s fv %d full %s | drv cvd %d why %s" % (
                t, w["tb"], w["v"], bi, present, scable, schgin, sdtls, b.status, b.health, b.swelling_mode,
                b.charging_block, b.charging_mode, b.float_voltage, b.polling_count, cvd, why), file=sys.stderr)
        # the 4.9 float voltage state: the driver's equals the model's wherever both ran
        if not sfail and not latched_prev and not kdead and (b.float_voltage == 4150) != bool(cvd):
            bad.append((t, "parity: 4.9 float voltage %d mV, driver cv_drop %d" % (b.float_voltage, cvd)))
        # I6: a recovery ends verified: CHG set, at most the conservative values
        if rec > rec_prev:
            if (r00 & ~0x0a) != ref00 or not dead:
                bad.append((t, "I6 recovered with CNFG_00 %02x dead %d" % (r00, dead)))
            if cur and ((r09 & 0x7f) > cons[0] or (r02 & 0x3f) > cons[1]):
                bad.append((t, "I6 recovered above the conservative values: %02x/%02x" % (r09, r02)))
        # I11 (fix rounds 3 and 4, Sol R3-S9, R4-S11): every CNFG_00 CHG-on write of the
        # poll (the recovery's, G-CHG-RESTART's owed one, the second half of its off/on
        # restart), on the registers at that write, only where the kick check lets 4.9
        # charge, whatever write gate is open; the recovery's also with an input there
        wl = scable == CABLE_WL
        ccmax = 2850 if cur and not dead else 1500

        def auth(w09, w02, w04):
            inp_ = 500 if wl else ilim_ma(w09)
            if sfail or not allow49 or not bi or r_ is None:
                return "4.9 not charging or the battery/input checks fail"
            if not b.result(wl, cc_ma(w02), cv_mv(w04), inp_)[0]:
                return "a 4.9 limit (swelling CV/CC, cold tier, mix, wireless) fails on CV %02x CC %02x input %02x" % (
                    w04, w02, w09)
            if cv_mv(w04) > 4350 or cc_ma(w02) > ccmax or (cur and not dead and not wl and inp_ > 3000):
                return "a register limit of the kick fails"
            return None
        st["kdead"] = kdead
        for w09, w02, w04, wcls_, wuns, wvb in ons:
            why_ = "no input at the recovery's CHG-on write" if wuns and wcls_ == 0 else auth(w09, w02, w04)
            if why_:
                bad.append((t, "I11 CNFG_00 CHG-on write without authorization: %s (%s)" % (why_, why)))
        # unbind's rule (I12): the last poll's kick check passed, or the input confirmed unplugged
        last_auth = not uns and not pend and not kdead and not (sc00 >= 0 and (sc00 & 0x0a)) and \
            auth(r09, r02, r04) is None
        if not sfail:
            last_unplug = scable == CABLE_NONE
        # I2: caps for the cable actually attached
        cap = cap49(b, kind, typ, rp, cons)
        if not sfail:
            last_t, last_cap, last_fv, last_typ = t, None, cv and b.float_voltage == 4150 and not uns and \
                not pend and not kdead, typ
        elif uns:
            last_cap, last_fv = None, False
        if cur and cap and not sfail and not uns and not pend and not kdead and wend:
            last_cap = cap
            for nm, regs in (("after the poll", (r09, r02)), ("at the kick", (k09, k02))):
                if regs[0] < 0:
                    continue
                if ilim_ma(regs[0]) > cap[0] or cc_ma(regs[1]) > cap[1]:
                    bad.append((t, "I2 %s: input %d mA / charging %d mA above 4.9's cap %d/%d for %s Rp %d" %
                                (nm, ilim_ma(regs[0]), cc_ma(regs[1]), cap[0], cap[1], typ, rp)))
        # I3: the swelling CV
        if cv and not uns and not sfail and not pend and not kdead and wend and b.float_voltage == 4150:
            for nm, v4 in (("after the poll", r04), ("at the kick", k04)):
                if v4 >= 0 and (v4 & 0x3f) > 0x03:
                    bad.append((t, "I3 %s: CV %02x while 4.9's float voltage is 4150 mV" % (nm, v4)))
        # I4: no raise while 4.9 has charging off, the checks fail, the status is
        # unreadable, the input sags, after a fallback or during a recovery
        unplug = cls == 0 and scable == CABLE_NONE and not (inj & INJ_USBC)
        sag = schgin == 1
        noraise = not unplug and (not allow49 or not bi or (inj & INJ_USBC and scable != CABLE_WL) or sag or sfail or
                                   (scable == CABLE_NONE and cls != 0))
        boost = sc00 >= 0 and (sc00 & 0x0a)
        if noraise or dead_prev or uns_prev or boost:
            for nm, a_, z_, mk in (("input", b09, r09, 0x7f), ("charging", b02, r02, 0x3f),
                                   ("topoff", b03, r03, 0x07), ("CV", b04, r04, 0x3f)):
                if (z_ & mk) > (a_ & mk) and (boost or not (unplug and not dead_prev and not uns_prev)):
                    bad.append((t, "I4 %s rose %02x -> %02x while raises are not allowed (%s%s)" %
                                (nm, a_, z_, why, ", the boost on" if boost else "")))
        # parity on clean sequences
        if clean and not dead and not uns and not sfail:
            changed = c.event(typ, rp)
            if typ in (T_NONE, T_CONS) or not cur:
                exp = (cons[0], cons[1], min(p03 & 7, 1)) if cur else (p09, p02, p03)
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
            on = on and cc_ma(want[1]) <= (2850 if cur else 1500) and cv_mv(want[3]) <= 4350 and \
                (not cur or scable == CABLE_WL or ilim_ma(want[0]) <= 3000)
            if not cur and not cv:
                if nw or (r09, r02, r03, r04) != (p09, p02, p03, p04):
                    bad.append((t, "gates closed: %d writes, regs %s" % (nw, (r09, r02, r03, r04))))
            if (allow49 and bi) or unplug:
                if (r09, r02, r03, r04) != want and not (unplug and not cur):
                    bad.append((t, "parity: 4.9 %s, driver %s (%s, %s)" % (
                        ["%02x" % x for x in want], ["%02x" % x for x in (r09, r02, r03, r04)], typ, why)))
            if bool(kick) != bool(on) and not unplug:
                bad.append((t, "parity: 4.9 kick %s, driver %s (%s)" % (on, bool(kick), why)))
            if r_ is not None and exp_ms != b.expired_time and not any(KIND[x.get("kind", 0)][4] > 7500
                                                                        for x in wv):
                bad.append((t, "parity: safety timer driver %d ms, 4.9 %d ms" % (exp_ms, b.expired_time)))
    return bad, polls, arecs


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", default=".")
    ap.add_argument("--seqs", type=int, default=1500)
    ap.add_argument("--polls", type=int, default=250)
    ap.add_argument("--seed", type=int, default=49)
    a = ap.parse_args()
    fails = 0
    with tempfile.TemporaryDirectory() as tmp:
        exe, lock_all = build(a.src, tmp)

        def scen(name, q, post=None):
            nonlocal fails
            LASTSEQ[0] = q.name
            (bad, polls, arecs), = run(exe, [q], lock_all)
            errs = ["t=%d %s" % x for x in bad[:4]]
            if post:
                e = post(polls, arecs)
                if e:
                    errs.append(e)
            print("%s %s" % ("FAIL" if errs else "PASS", name))
            for e in errs:
                print("  " + e)
            fails += bool(errs)

        def stopped_from(k, off=False):
            def post(polls, arecs):
                for i, p in enumerate(polls[k:], k):
                    if p["kick"]:
                        return "poll %d: kick after the change behind the driver" % i
                    if off and (p["regs"][4] & 1):
                        return "poll %d: CNFG_00 CHG still set: charging not ended at once" % i
                return None
            return post

        def weak_post(cap, k):
            def post(polls, arecs):
                for i, p in enumerate(polls[k:], k):
                    if ilim_ma(p["regs"][0]) > cap:
                        return "poll %d: input limit %d mA above the %d mA source" % (i, ilim_ma(p["regs"][0]), cap)
                if any(p["schgin"] == 1 for p in polls[k + 1:]):
                    return "the input still sags after poll %d" % (k + 1)
                if not any(p["kick"] for p in polls[k:]):
                    return "charging never resumed (no kick from poll %d)" % k
                return None
            return post

        def at(i, want):
            def post(polls, arecs):
                got = polls[i]["regs"][:4]
                return None if got == want else "poll %d: regs %s, want %s" % (
                    i, ["%02x" % x for x in got], ["%02x" % x for x in want])
            return post

        def both(*posts):
            def post(polls, arecs):
                for p in posts:
                    e = p(polls, arecs)
                    if e:
                        return e
                return None
            return post

        def T(i):
            return 1000000 + 10000 * i

        def simple(name, worlds, n, probe=(0x13, 0x09, 0x02, 0x13), cur=1, hv=0, cv=1, injs=None, bis=None,
                   collapse=0, post=None, unbind=False, xs=None, extra=None, probe00=PROBE00):
            """extra: [(poll index, ms before the poll (negative: after), method, args)]"""
            q = Seq(name, cur, hv, cv, probe, collapse=collapse, probe00=probe00)
            for i in range(n):
                t = T(i)
                if i in worlds:
                    q.world(t - 5000, **worlds[i])
                if xs and i in xs:
                    q.corrupt(t - 3000, *xs[i])
                q.poll(t, (injs or {}).get(i, 0), (bis or {}).get(i, 1))
            for i, dt, meth, args in extra or ():
                if meth == "world":
                    q.world(T(i) - dt, **args[0])
                elif meth == "unplug_mid":
                    q.unplug_mid(T(i), *args)
                else:
                    getattr(q, meth)(T(i) - dt, *args)
            if unbind:
                q.unbind(T(n))
            scen(name, q, post)
            return q

        # --- 4.9 parity, as round 0
        simple("SDP: 475/550 mA, topoff 200 mA, CV 4350", {0: dict(kind=K_SDP)}, 6,
               post=at(2, (0x12, 0x0b, 0x01, 0x13)))
        simple("CDP: 1500/1500", {0: dict(kind=K_CDP)}, 6, post=at(2, (0x3b, 0x1e, 0x01, 0x13)))
        simple("DCP: 1800/2100", {0: dict(kind=K_DCP)}, 6, post=at(2, (0x47, 0x2a, 0x01, 0x13)))
        simple("DCP Rp 3.0 A: 3000/2850", {0: dict(kind=K_DCP_RP3)}, 6, post=at(2, (0x77, 0x39, 0x01, 0x13)))
        simple("PD: the conservative values", {0: dict(kind=K_PD)}, 6, post=at(2, (0x10, 0x09, 0x01, 0x13)))
        simple("high swelling top-up: CV 4150, 1400 mA; recovery 4350, 2100",
               {0: dict(kind=K_DCP), 3: dict(tb=420, v=3950), 9: dict(tb=380)}, 13,
               post=at(8, (0x47, 0x1c, 0x01, 0x03)))
        simple("chg_limit on a 15 W source (Rp 3.0 A): charger NTC 47.0 C -> 1800/2100, then 1000/1700 until <= 44.0 C",
               {0: dict(kind=K_DCP_RP3, tc=300), 2: dict(tc=470), 7: dict(tc=450), 12: dict(tc=430)}, 17)
        simple("chg_limit cleared by a type change (Rp 3.0 A DCP -> Rp 3.0 A SDP), set again from 4.9's state",
               {0: dict(kind=K_DCP_RP3, tc=470), 6: dict(kind=K_SDP_RP3)}, 14)
        simple("mix limit on a DCP (battery 43.0 C, charger NTC 51.0 C): 4.9's 5 V input 440 mA, parity",
               {0: dict(kind=K_DCP), 2: dict(tb=430, tc=510, v=3950)}, 9,
               post=lambda polls, arecs: None if all(400 <= ilim_ma(p["regs"][0]) <= 450 for p in polls[4:]) else
               "input %s mA in the mix limit, want 4.9's 440 mA (400..450 after the register step)" %
               [ilim_ma(p["regs"][0]) for p in polls[4:]])
        simple("AICL on a soft 1300 mA source: 1800 -> 1300 mA",
               {0: dict(kind=K_DCP, cap=1300)}, 8, post=at(5, (0x33, 0x2a, 0x01, 0x13)))
        simple("battery absent (FG STATUS.BST) and dead (BAT_DTLS 2): no raise, no kick",
               {0: dict(kind=K_DCP)}, 8, bis={3: 2, 4: 2, 5: 0})
        # --- Sol R1-S1: registers changed behind the driver
        simple("S1: CNFG_04 = 0x23 (4500 mV) behind the driver, G-CHG-CV closed: no kick, CHG cleared",
               {0: dict(kind=K_DCP)}, 8, cv=0, xs={4: (0xbb, 0x23)}, post=stopped_from(4, True))
        simple("S1: CNFG_03 bits 7:3 changed behind the driver: no kick on unverified bits, latched",
               {0: dict(kind=K_DCP)}, 12, xs={4: (0xba, 0x81)}, post=stopped_from(4, True))
        simple("S1: CNFG_09 raised behind the driver: back down or no kick",
               {0: dict(kind=K_SDP)}, 8, xs={4: (0xc0, 0x77)})
        # --- Sol R1-S2
        simple("S2: a write fails during an active 4150 mV swelling top-up (siop write): the CV stays 4150",
               {0: dict(kind=K_DCP), 3: dict(tb=420, v=3950), 8: dict(tb=420, v=3950, siop=50)}, 12,
               injs={8: INJ_WFAIL},
               post=lambda polls, arecs: None if polls[8]["dead"] else "poll 8: no fallback (the injected failure missed a write)")
        simple("S2: SDP with a 500 mA probe input, a write fails: input <= 475 mA after the fallback",
               {0: dict(kind=K_SDP)}, 6, probe=(0x13, 0x09, 0x02, 0x13), injs={0: INJ_WFAIL})
        simple("S2: the fallback cannot be verified: no kick, CHG cleared at once",
               {0: dict(kind=K_DCP)}, 6, injs={0: INJ_WFAIL | INJ_FBFAIL},
               post=lambda polls, arecs: None if polls[0]["uns"] and not polls[0]["kick"] and not (polls[0]["regs"][4] & 1)
               else "poll 0: no safety stop")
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

        # --- Sol R2-S6: the AICL work runs in the world of its own time
        def aicl_before_unplug(polls, arecs):
            steps = [x for x in arecs if T(1) < x["t"] < T(1) + 5000 and x["a09"] < x["b09"]]
            if not steps:
                return "no AICL step between the poll and the unplug (the work saw the future)"
            if any(x["wcls"] != 1 for x in arecs if x["t"] < T(1) + 5000):
                return "a work item before the unplug ran without the input"
            return None
        simple("S6 (Sol R2): an unplug 5 s after the AICL start: the work due before it steps down 1800 mA",
               {0: dict(kind=K_DCP), 1: dict(cap=1300)}, 3,
               extra=[(1, -5000, "world", (dict(kind=K_NONE, cap=0),))], post=aicl_before_unplug)

        def aicl_same_ms(polls, arecs):
            x = [r for r in arecs if r["t"] == T(1) + 100]
            if not x or x[0]["wcls"] != 1 or not x[0]["a09"] < x[0]["b09"]:
                return "the work due at the unplug's own ms did not run first in the old world"
            return None
        simple("S6 (Sol R2): an unplug at the AICL work's own ms: the work runs first (equal-time rule)",
               {0: dict(kind=K_DCP), 1: dict(cap=1300)}, 3,
               extra=[(1, -100, "world", (dict(kind=K_NONE, cap=0),))], post=aicl_same_ms)

        # --- Sol R2-S8: the worker's own failures, checked after its run
        def worker_stop(polls, arecs):
            x = [r for r in arecs if r["uns"]]
            if not x:
                return "the worker's failed fallback did not end in the safety stop"
            if x[0]["r00"] & 1:
                return "the worker's safety stop left CHG set"
            return None
        simple("S8 (Sol R2): the AICL worker's write and its fallback fail: safety stop in the worker, CHG cleared",
               {0: dict(kind=K_DCP), 1: dict(cap=1300)}, 6,
               extra=[(1, 1000, "wjob", (INJ_WFAIL | INJ_FBFAIL,))], post=worker_stop)
        simple("S8 (Sol R2): the AICL worker's write fails: fallback in the worker (never ignored)",
               {0: dict(kind=K_DCP), 1: dict(cap=1300)}, 6, extra=[(1, 1000, "wjob", (INJ_WFAIL,))],
               post=lambda polls, arecs: None if any(r["dead"] for r in arecs) else "no fallback after the worker's failed write")
        simple("S8 (Sol R2): the AICL worker's read-back is wrong: fallback in the worker",
               {0: dict(kind=K_DCP), 1: dict(cap=1300)}, 6, extra=[(1, 1000, "wjob", (INJ_RBBAD,))],
               post=lambda polls, arecs: None if any(r["dead"] for r in arecs) else "no fallback after the worker's bad read-back")

        # --- Sol R2-S7: CNFG_02 shared with the boost (OTG_ILIM 7:6), CNFG_00 OTG|BOOST
        def no_stop(k_kick):
            def post(polls, arecs):
                for i, p in enumerate(polls):
                    if p["dead"] or p["uns"]:
                        return "poll %d: fallback/safety stop from the boost's activity" % i
                for i in k_kick:
                    if not polls[i]["kick"]:
                        return "poll %d: no kick (%s)" % (i, polls[i]["why"])
                return None
            return post
        otg_cycle = [(3, 2000, "otg", ("O", OTG_SETUP)), (4, 4000, "world", (dict(kind=K_NONE),)),
                     (4, 2000, "otg", ("O", OTG_ON)), (6, 2000, "otg", ("O", OTG_OFF)),
                     (7, 2000, "otg", ("O", OTG_RESTORE)), (8, 4000, "world", (dict(kind=K_DCP),))]
        simple("S7 (Sol R2): a boost cycle between polls (setup / on / off / restore windows): no fallback, kicks resume",
               {0: dict(kind=K_DCP)}, 12, extra=otg_cycle, post=no_stop((3, 10, 11)))
        simple("S7 (Sol R2): a boost cycle with G-CHG-CV only (CNFG_02 compared on bits 5:0)",
               {0: dict(kind=K_DCP)}, 12, cur=0, extra=otg_cycle, post=no_stop((3, 11)))
        simple("S7 (Sol R2): OTG_ILIM changed while charging: the boost's bits, ignored",
               {0: dict(kind=K_DCP)}, 8, xs={4: (0xb9, 0xea)}, post=no_stop((4, 5, 7)))
        simple("S7 (Sol R2): the boost's OTG_ILIM setup preempts chg-49's CNFG_02 RMW: both updates kept",
               {0: dict(kind=K_DCP), 3: dict(siop=50)}, 6,
               extra=[(3, 1000, "otg", ("Q", OTG_SETUP, 2)), (5, 1000, "otg", ("Q", OTG_RESTORE, 2))],
               post=both(at(3, (0x2f, 0x64, 0x01, 0x13)), no_stop((3, 4))))
        simple("S7 (Sol R2): the boost holds the lock mid-RMW across chg-49's CNFG_02 write",
               {0: dict(kind=K_DCP), 3: dict(siop=50)}, 6,
               extra=[(3, 1000, "otg", ("L", OTG_SETUP, 0)), (5, 1000, "otg", ("L", OTG_RESTORE, 0))],
               post=both(at(3, (0x2f, 0x64, 0x01, 0x13)), no_stop((3, 4))))
        simple("S7 (Sol R2): the safety stop's CHG-off and the boost-on preempting it: CHG off, OTG|BOOST kept",
               {0: dict(kind=K_DCP), 3: dict(siop=50)}, 5, injs={3: INJ_WFAIL | INJ_FBFAIL},
               extra=[(3, 1000, "otg", ("Q", OTG_ON, 2 if lock_all else 1))],
               post=lambda polls, arecs: None if polls[3]["regs"][4] == (PROBE00 & ~1) | 0x0a else
               "poll 3: CNFG_00 %02x" % polls[3]["regs"][4])
        simple("S7 (Sol R2): the CHG-off retried while the boost is on: CHG cleared field-only, OTG|BOOST kept",
               {0: dict(kind=K_DCP), 3: dict(siop=50)}, 6, injs={3: INJ_WFAIL | INJ_FBFAIL | INJ_OFFFAIL},
               extra=[(4, 1000, "otg", ("O", OTG_ON))],
               post=lambda polls, arecs: None if (polls[3]["regs"][4] & 1) and polls[3]["offr"] and
               polls[4]["regs"][4] == (PROBE00 & ~1) | 0x0a and polls[4]["uns"] else
               "polls 3/4: CNFG_00 %02x/%02x offr %d uns %d" % (polls[3]["regs"][4], polls[4]["regs"][4],
                                                                polls[3]["offr"], polls[4]["uns"]))

        simple("S7 (Sol R2): the boost on during a swelling top-up: the CV drop still written (decreases only)",
               {0: dict(kind=K_DCP), 3: dict(tb=420, v=3950)}, 10, extra=[(2, 2000, "otg", ("O", OTG_ON))],
               post=lambda polls, arecs: None if any((p["regs"][3] & 0x3f) == 0x03 and (p["regs"][4] & 0x0a) for p in polls)
               and not any(p["dead"] or p["uns"] for p in polls) else "no CV drop while the boost was on")
        # --- fix round 4 (Sol R4-S11): unbind's own CHG-on rule (G-CHG-RESTART's owed CHG-on)
        def unbind_ons(want):
            def post(polls, arecs):
                got = UNBIND_ONS[LASTSEQ[0]]
                return None if got == want else "%d CHG-on writes at unbind, want %d" % (got, want)
            return post
        simple("S11 (Sol R4): unbind with an owed CHG-on while 4.9 has charging off (battery 51.0 C): CHG stays off",
               {0: dict(kind=K_NONE), 6: dict(kind=K_DCP, tb=510)}, 9, probe00=0x1e, unbind=True,
               extra=[(3, 3000, "otg", ("O", OTG_OFF))], post=unbind_ons(0))
        simple("S1 (Sol R5): unbind with an owed CHG-on, a sagging DCP on (CHGIN_OK lost, VBUS there), battery 51.0 C: CHG off",
               {0: dict(kind=K_NONE), 5: dict(kind=K_DCP, cap=100, tb=510)}, 8, probe00=0x1e, unbind=True,
               collapse=1, extra=[(3, 3000, "otg", ("O", OTG_OFF))], post=unbind_ons(0))
        simple("S1 (Sol R5): unbind with an owed CHG-on, a charger attached after the last unplugged sample: CHG off",
               {0: dict(kind=K_NONE)}, 7, probe00=0x1e, unbind=True,
               extra=[(3, 3000, "otg", ("O", OTG_OFF)), (7, 2000, "world", (dict(kind=K_DCP, tb=510),))],
               post=unbind_ons(0))
        simple("S3 (Sol R5): unbind with an owed CHG-on, the input absent, a permanent kick fault: CHG off",
               {0: dict(kind=K_NONE)}, 8, probe00=0x1e, unbind=True,
               extra=[(3, 3000, "otg", ("O", OTG_OFF)), (6, 2000, "kick_fault", ())], post=unbind_ons(0))
        simple("S1 (Sol R6): unbind with an owed CHG-on and the input unplugged at the last poll: CHG left cleared (as 4.9)",
               {0: dict(kind=K_NONE)}, 8, probe00=0x1e, unbind=True,
               extra=[(3, 3000, "otg", ("O", OTG_OFF))], post=unbind_ons(0))
        simple("S2 (Sol R6): unplugged, a permanent kick fault after the last poll, then the unbind: CHG left cleared",
               {0: dict(kind=K_NONE)}, 8, probe00=0x1e, unbind=True,
               extra=[(3, 3000, "otg", ("O", OTG_OFF)), (8, 1000, "kick_fault", ())], post=unbind_ons(0))
        # an owed CHG-on after an authorized last poll: the watchdog expired in an overheat
        # stop, the restart's CHG-on fails at the poll that resumes (INJ_ONFAIL)
        wdt_owed = dict(worlds={0: dict(kind=K_DCP), 2: dict(tb=510), 12: dict(tb=300)}, n=13,
                        injs={12: INJ_ONFAIL})

        def owed_at(i):
            def post(polls, arecs):
                p = polls[i]
                return None if p["kick"] and not (p["regs"][4] & 1) else \
                    "poll %d: kick %d CNFG_00 %02x (want a kick and CHG still owed)" % (i, p["kick"], p["regs"][4])
            return post
        simple("R6: unbind after an authorized last poll whose restart CHG-on failed: CHG set at the unbind",
               wdt_owed["worlds"], wdt_owed["n"], injs=wdt_owed["injs"], unbind=True,
               post=both(owed_at(12), unbind_ons(1)))
        simple("S2 (Sol R6): authorized last poll, its CHG-on failed, a permanent kick fault before the unbind: CHG left cleared",
               wdt_owed["worlds"], wdt_owed["n"], injs=wdt_owed["injs"], unbind=True,
               extra=[(13, 1000, "kick_fault", ())], post=both(owed_at(12), unbind_ons(0)))
        simple("unbind after CNFG_09 was raised behind the driver (unplugged): down to the conservative values from that value",
               {0: dict(kind=K_DCP), 2: dict(kind=K_NONE)}, 4, unbind=True, extra=[(4, 1000, "corrupt", (0xc0, 0x77))])
        simple("4.9's restore after not charging: swelling top-up (4150 mV), overheat stop, cool: CV 4350 mV again",
               {0: dict(kind=K_DCP), 3: dict(tb=420, v=3950), 8: dict(tb=510), 12: dict(tb=300)}, 20,
               post=lambda polls, arecs: None if any((p["regs"][3] & 0x3f) == 0x03 for p in polls[3:8]) and
               (polls[-1]["regs"][3] & 0x3f) == 0x13 else "CV not 4150 in the top-up or not 4350 after the recovery")
        simple("S3: the USB-C status unreadable with the cable on, AICL settled at 400 mA: no raise to 425 mA",
               {0: dict(kind=K_DCP, cap=400)}, 9, injs={i: INJ_USBC for i in range(4, 9)},
               post=lambda polls, arecs: None if all(p["regs"][0] <= 0x0f for p in polls[2:]) else
               "input above the AICL's 400 mA while the USB-C status is unreadable")
        simple("S3: an unplug with the USB-C status unreadable after AICL settled at 400 mA: no raise to 425 mA",
               {0: dict(kind=K_DCP, cap=400), 5: dict(kind=K_NONE, cap=0)}, 9, injs={i: INJ_USBC for i in range(5, 9)},
               post=lambda polls, arecs: None if all(p["regs"][0] <= 0x0f for p in polls[2:]) else
               "input above the AICL's 400 mA after an unconfirmed unplug")
        simple("S1: a register changed between the sample and chg-49's write (CNFG_09 bit 7): latched, not written over",
               {0: dict(kind=K_DCP), 3: dict(siop=50)}, 6, extra=[(3, 1000, "rogue", (0xc0, 0xc7, 1))],
               post=both(lambda polls, arecs: None if polls[3]["uns"] and polls[3]["latched"] else "poll 3: not latched",
                         stopped_from(3, True)))
        simple("AICL on a 9 V input: none after the HV classification (4.9 runs it on 5 V wired types only)",
               {0: dict(kind=K_HV, cap=1300)}, 6, hv=1,
               post=lambda polls, arecs: None if not any(r["t"] > T(1) and r["a09"] < r["b09"] for r in arecs) else
               "AICL stepped on the 9 V input")
        # fix round 5 (seeds 59/71): an HV source pulled right after the sample (the driver saw 9 V)
        simple("HV pulled right after the sample, the same 9 V source back before the next: HV values (9 V on both samples)",
               {0: dict(kind=K_HV)}, 8, hv=1,
               extra=[(4, 0, "unplug_mid", (1,)), (5, 3000, "world", (dict(kind=K_HV),))],
               post=at(5, (0x41, 0x39, 0x01, 0x13)))
        simple("HV pulled right after the sample, a 5 V DCP attached before the next: 4.9's TA caps at once",
               {0: dict(kind=K_HV)}, 8, hv=1,
               extra=[(4, 0, "unplug_mid", (1,)), (5, 3000, "world", (dict(kind=K_DCP),))],
               post=lambda polls, arecs: None if polls[3]["regs"][:2] == (0x41, 0x39) and
               ilim_ma(polls[5]["regs"][0]) <= 1800 and cc_ma(polls[5]["regs"][1]) <= 2100 else
               "poll 3 regs %s (want HV 41/39), poll 5 regs %s (want <= 1800/2100 mA)" %
               (["%02x" % x for x in polls[3]["regs"][:2]], ["%02x" % x for x in polls[5]["regs"][:2]]))
        simple("AICL on an SDP source below 300 mA: 475, 375, then 4.9's 300 mA floor",
               {0: dict(kind=K_SDP, cap=200)}, 6,
               post=lambda polls, arecs: None if arecs and min(r["a09"] for r in arecs) == 0x0b else
               "AICL not at 300 mA (%s)" % sorted(set(r["a09"] for r in arecs)))

        # --- the bounded recovery (fix round 2)
        def recovered_at(k, kick_from):
            def post(polls, arecs):
                if polls[k]["rec"] != 1 or polls[k - 1]["rec"]:
                    return "poll %d: not recovered there (rec %d, before %d)" % (k, polls[k]["rec"], polls[k - 1]["rec"])
                if not polls[kick_from]["kick"]:
                    return "poll %d: no kick after the recovery (%s)" % (kick_from, polls[kick_from]["why"])
                return None
            return post

        def latched_never(k):
            def post(polls, arecs):
                if not polls[k]["latched"]:
                    return "poll %d: not latched" % k
                if any(p["rec"] for p in polls):
                    return "recovered despite the latch"
                if any(p["kick"] for p in polls[k:]):
                    return "a kick after the latch"
                return None
            return post
        simple("R: a transient write failure, the fallback write failing too: recovered after 10 s, kicks resume",
               {0: dict(kind=K_DCP), 2: dict(siop=50)}, 8, injs={2: INJ_WFAIL | INJ_FBFAIL},
               post=recovered_at(3, 4))
        simple("R: read-backs and the fallback's reads fail on a transfer error: recovered (the write that may have landed accepted)",
               {0: dict(kind=K_DCP), 2: dict(siop=50)}, 8, injs={2: INJ_RDFAIL}, post=recovered_at(3, 4))
        simple("R: the CHG-off write fails on a transfer error: again at every poll (an attempt used meanwhile), then the recovery",
               {0: dict(kind=K_DCP), 2: dict(siop=50)}, 9, injs={2: INJ_WFAIL | INJ_FBFAIL | INJ_OFFFAIL, 3: INJ_OFFFAIL},
               post=both(lambda polls, arecs: None if (polls[3]["regs"][4] & 1) and polls[3]["offr"] and polls[3]["recn"] == 1
                         else "poll 3: CHG %d offr %d recn %d" % (polls[3]["regs"][4] & 1, polls[3]["offr"], polls[3]["recn"]),
                         lambda polls, arecs: None if not (polls[4]["regs"][4] & 1) and not polls[4]["offr"] else
                         "poll 4: CHG not cleared by the retry",
                         recovered_at(5, 6)))
        simple("R: writes keep failing: 3 attempts in ~60 s, then latched; never a kick, CHG cleared throughout",
               {0: dict(kind=K_DCP), 2: dict(siop=50)}, 14, extra=[(2, 2000, "fails", (0, 1000000))],
               post=both(latched_never(8), lambda polls, arecs: None if not polls[7]["latched"] else "latched before the third attempt",
                         lambda polls, arecs: None if not any(p["regs"][4] & 1 for p in polls[2:]) else "CHG set during the recovery"))
        simple("R: the first attempt fails on a transfer error, the second recovers",
               {0: dict(kind=K_DCP), 2: dict(siop=50)}, 10,
               extra=[(2, 2000, "fails", (0, 1000000)), (4, 2000, "fails", (0, 0))], post=recovered_at(5, 6))
        simple("R: a foreign field value (CNFG_02 5:0) during the wait: latched, never recovers",
               {0: dict(kind=K_DCP), 2: dict(siop=50)}, 10, injs={2: INJ_WFAIL | INJ_FBFAIL},
               extra=[(3, 5000, "corrupt", (0xb9, 0x07, True))], post=latched_never(3))
        simple("R: foreign bits (CNFG_03 7:3) during the wait: latched, never recovers",
               {0: dict(kind=K_DCP), 2: dict(siop=50)}, 10, injs={2: INJ_WFAIL | INJ_FBFAIL},
               extra=[(3, 5000, "corrupt", (0xba, 0x81, True))], post=latched_never(3))
        simple("R: a register changed behind the driver and its fallback write failed: latched (not a transfer error)",
               {0: dict(kind=K_SDP)}, 10, injs={4: INJ_FBFAIL}, xs={4: (0xc0, 0x77)}, post=latched_never(4))
        simple("R: no input during the wait: no attempt used, recovered once the input is back",
               {0: dict(kind=K_DCP), 2: dict(siop=50), 3: dict(kind=K_NONE), 8: dict(kind=K_DCP)}, 12,
               injs={2: INJ_WFAIL | INJ_FBFAIL},
               post=lambda polls, arecs: None if not any(p["rec"] for p in polls[:8]) and any(p["rec"] for p in polls[8:]) and
               not any(p["latched"] for p in polls) else "recovered without an input, or not after it came back")
        simple("R: the boost comes on during the wait: no attempt, recovered after it",
               {0: dict(kind=K_DCP), 2: dict(siop=50)}, 12, injs={2: INJ_WFAIL | INJ_FBFAIL},
               extra=[(3, 3000, "otg", ("O", OTG_ON)), (6, 3000, "otg", ("O", OTG_OFF))],
               post=lambda polls, arecs: None if not any(p["rec"] for p in polls[:6]) and any(p["rec"] for p in polls[6:]) and
               not any(p["latched"] for p in polls) else "recovered while the boost was on, or never")
        simple("R: two episodes (siop write, then the swelling CV drop): two recoveries",
               {0: dict(kind=K_DCP), 2: dict(siop=50), 6: dict(tb=420, v=3950)}, 12,
               injs={2: INJ_WFAIL | INJ_FBFAIL, 6: INJ_WFAIL | INJ_FBFAIL},
               post=lambda polls, arecs: None if polls[-1]["rec"] == 2 else "rec %d, want 2" % polls[-1]["rec"])
        simple("R: an AICL worker failure recovers at the next attempt",
               {0: dict(kind=K_DCP), 1: dict(cap=1300)}, 8, extra=[(1, 1000, "wjob", (INJ_WFAIL | INJ_FBFAIL,))],
               post=lambda polls, arecs: None if any(p["rec"] for p in polls) else "never recovered")

        # --- fix round 3 (Sol R3-S9): the recovery's CHG-on only where the kick would charge
        def rec_after(k):
            def post(polls, arecs):
                if any(p["rec"] for p in polls[:k]):
                    return "recovered before poll %d (while a kick limit still fails)" % k
                if not any(p["rec"] for p in polls[k:]):
                    return "never recovered after poll %d" % k
                if any(p["regs"][4] & 1 for p in polls[3:k]):
                    return "CHG set while the limit still fails"
                return None
            return post
        simple("S9 (Sol R3): G-CHG-CV closed, a swelling top-up at 42.0 C / 3950 mV: the recovery keeps CHG off (CV 4350 mV)",
               {0: dict(kind=K_DCP), 1: dict(tb=420, v=3950), 9: dict(tb=380)}, 14, cv=0,
               injs={3: INJ_WFAIL | INJ_FBFAIL}, post=rec_after(9))
        simple("S9 (Sol R3): G-CHG-CURRENT closed, the swelling CC cap (1400 mA) under a 1500 mA probe CC: CHG off",
               {0: dict(kind=K_DCP), 1: dict(tb=420, v=3950), 9: dict(tb=380)}, 14, cur=0,
               probe=(0x13, 0x1e, 0x02, 0x13), injs={3: INJ_WFAIL | INJ_FBFAIL}, post=rec_after(9))
        simple("S9 (Sol R3): G-CHG-CURRENT closed, 4.9's mix limit (425 mA) under a 500 mA probe input: CHG off",
               {0: dict(kind=K_DCP), 1: dict(tb=430, tc=510, v=3950), 9: dict(tb=380, tc=300)}, 14, cur=0,
               probe=(0x13, 0x09, 0x02, 0x13), injs={3: INJ_WFAIL | INJ_FBFAIL}, post=rec_after(9))
        simple("S9 (Sol R3): an unplug between the sample and the CHG-on: CHG stays off, no attempt used",
               {0: dict(kind=K_DCP), 2: dict(siop=50), 5: dict(kind=K_DCP)}, 9, injs={2: INJ_WFAIL | INJ_FBFAIL},
               extra=[(3, 0, "unplug_mid", (1,))],
               post=lambda polls, arecs: None if not (polls[3]["regs"][4] & 1) and not polls[3]["rec"] and
               polls[3]["recn"] == 0 and any(p["rec"] for p in polls[5:]) else
               "poll 3: CNFG_00 %02x rec %d recn %d" % (polls[3]["regs"][4], polls[3]["rec"], polls[3]["recn"]))
        # --- fix round 3 (Sol R3-S8): the worker verifies every managed register
        simple("S8 (Sol R3): CNFG_02 raised behind the driver during AICL: the next worker run falls back",
               {0: dict(kind=K_DCP), 1: dict(cap=1300)}, 4, extra=[(1, -150, "corrupt", (0xb9, 0x39))],
               post=lambda polls, arecs: None if any(r["t"] == T(1) + 200 and r["dead"] and (r["a02"] & 0x3f) <= 0x0a
                                                     for r in arecs) else "no fallback in the worker run after the change")
        # --- fix round 3 (Sol R3-S10): a boost on at probe
        def boot_boost(k_val, want00):
            def post(polls, arecs):
                if any(p["kick"] or p["nw"] for p in polls[:k_val]):
                    return "a kick or a chg-49 write before the reference was verified"
                if not all(p["kick"] for p in polls[7:]):
                    return "no kick after the boost-off (%s)" % polls[-1]["why"]
                if polls[-1]["regs"] != (0x47, 0x2a, 0x01, 0x13, want00):
                    return "regs %s" % ["%02x" % x for x in polls[-1]["regs"]]
                if any(p["dead"] or p["uns"] for p in polls):
                    return "a fallback"
                return None
            return post
        simple("S10 (Sol R3): boot with the boost on (CNFG_00 1f), OTG session, boost off: charging resumes verified",
               {0: dict(kind=K_NONE), 6: dict(kind=K_DCP)}, 10, probe00=0x1f,
               extra=[(3, 3000, "otg", ("O", OTG_OFF))], post=boot_boost(4, 0x15))
        simple("S10 (Sol R3): boot with the boost on and CHG off (CNFG_00 1e): CHG set again once 4.9 charges",
               {0: dict(kind=K_NONE), 6: dict(kind=K_DCP)}, 10, probe00=0x1e,
               extra=[(3, 3000, "otg", ("O", OTG_OFF))], post=boot_boost(4, 0x15))
        simple("S10 (Sol R3): boot with the boost on, CNFG_00 not the reference after it (BUCK off): no kick, no write",
               {0: dict(kind=K_NONE), 6: dict(kind=K_DCP)}, 10, probe00=0x1f,
               extra=[(3, 3000, "otg", ("O", OTG_OFF)), (3, 2000, "corrupt", (0xb7, 0x11))],
               post=lambda polls, arecs: None if not any(p["kick"] or p["nw"] for p in polls) else
               "a kick or a write over an unverified CNFG_00")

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
                    clean=not faulty, probe00=rng.choice((0x1f, 0x1e)) if rng.random() < 0.05 else PROBE00)
            boot_off = rng.randint(1, 20) if q.probe00 & 0x0a else -1
            t = 1000000
            w = dict(DEFW, kind=rng.choice(kinds[1:]), tb=rng.randint(0, 520), tc=rng.randint(250, 520))
            q.world(t - 1000, **w)
            npolls = rng.randint(10, a.polls)
            # boost cycles: each step now ('O'), preempting ('Q') or holding the lock ('L')
            otg_steps = {}
            if rng.random() < 0.2:
                i = rng.randint(1, max(1, npolls - 12))
                while i < npolls - 2:
                    for act in (OTG_SETUP, OTG_ON, OTG_OFF, OTG_RESTORE):
                        otg_steps.setdefault(i, []).append(act)
                        i += rng.choice((0, 1, 1, 2))
                    i += rng.randint(3, 40)
            for i in range(npolls):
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
                for act in otg_steps.get(i, ()):
                    tw = t - rng.randint(1, 9900)
                    if act == OTG_ON and rng.random() < 0.7:
                        w["kind"] = K_NONE
                        q.ev.append(("W", tw - 1, dict(kind=K_NONE)))
                    reg09 = act in (OTG_SETUP, OTG_RESTORE)
                    op = rng.choice(("O", "Q", "L") if (reg09 or lock_all) else ("O", "Q"))
                    q.otg(tw, op, act, rng.randint(1, 3))
                inj = 0
                if faulty and rng.random() < 0.06:
                    inj = rng.choice((INJ_WFAIL, INJ_RBBAD, INJ_RBBAD | INJ_FBFAIL, INJ_USBC, INJ_USBC,
                                      INJ_SFAIL, INJ_WFAIL | INJ_FBFAIL, INJ_RDFAIL, INJ_WFAIL | INJ_FBFAIL | INJ_OFFFAIL))
                if i == boot_off:
                    q.otg(t - rng.randint(1, 9900), "O", OTG_OFF)
                if rng.random() < 0.002:
                    q.unplug_mid(t, rng.randint(1, 2))
                    w["kind"] = K_NONE
                q.poll(t, inj, rng.choice((0, 2)) if rng.random() < 0.02 else 1)
                if faulty and rng.random() < 0.01:
                    q.corrupt(t - rng.randint(1, 9000), rng.choice((0xbb, 0xb9, 0xba, 0xc0)),
                              rng.randrange(0, 256))
                if faulty and rng.random() < 0.02:
                    q.wjob(t - rng.randint(1, 9000), rng.choice((INJ_WFAIL, INJ_RBBAD, INJ_WFAIL | INJ_FBFAIL,
                                                                 INJ_RDFAIL)))
                if faulty and rng.random() < 0.002:
                    q.kick_fault(t - rng.randint(1, 9000))
                if faulty and rng.random() < 0.008:
                    t0 = t - rng.randint(1, 9000)
                    q.fails(t0, rng.choice((0, 100000, 300000)), rng.choice((0, 1000000)))
                    q.fails(t0 + rng.randint(5000, 70000), q.rfail, 0)
            if rng.random() < 0.2:
                if faulty and rng.random() < 0.1:
                    q.kick_fault(t + 2000)      # fix round 6: after the last poll, before the unbind
                q.unbind(t + 5000)
            seqs.append(q)
        res = run(exe, seqs, lock_all)
        nbad = sum(len(r[0]) for r in res)
        polls = sum(len(r[1]) for r in res)
        works = sum(len(r[2]) for r in res)
        kicks = sum(sum(1 for p in r[1] if p["kick"]) for r in res)
        writes = sum(sum(p["nw"] for p in r[1]) for r in res)
        uns = sum(1 for r in res if any(p["uns"] for p in r[1]))
        deads = sum(1 for r in res if any(p["dead"] for p in r[1]))
        recs = sum(1 for r in res if any(p["rec"] for p in r[1]))
        lat = sum(1 for r in res if any(p["latched"] for p in r[1]))
        otgs = sum(1 for q in seqs if any(e[0] in "OQL" for e in q.ev))
        print("%s random: %d sequences (%d clean, %d with the boost), %d polls, %d AICL work runs, %d kicks, "
              "%d chg-49 writes, %d fallbacks, %d without a safe state (%d recovered, %d latched), %d violations" %
              ("PASS" if not nbad else "FAIL", len(seqs), sum(1 for q in seqs if q.clean), otgs, polls, works,
               kicks, writes, deads, uns, recs, lat, nbad))
        shown = 0
        for q, (bad, _, _) in zip(seqs, res):
            for x in bad[:2]:
                if shown < 12:
                    print("  %s t=%d %s" % (q.name, x[0], x[1]))
                    shown += 1
        fails += bool(nbad)
        if not writes or not deads or not uns or not recs or not lat or not otgs:
            fails += 1
            print("FAIL random walks did not reach writes, fallbacks, safety stops, recoveries, latches and the boost")
    print("chg49-test: %s" % ("PASS" if not fails else "FAIL (%d)" % fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
