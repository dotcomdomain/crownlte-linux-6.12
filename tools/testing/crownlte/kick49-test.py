#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
int13-fix r2/r3: the charger watchdog kick's policy against 4.9.

Compiles the driver's own mx_kick_t49() / mx_kick_t49_limit() and helpers
(cut out of drivers/power/supply/max77705-ro-battery.c with the T49_*
constants) on the host and runs them poll by poll (10 s) against a model of
4.9's sec_battery.c written from the 4.9 source: sec_bat_monitor_work()
order (voltage check with the recharge every poll; safety timer expiry,
temperature, swelling and full checks every full poll, 30 s;
continue_monitor with the input limits and the safety timer),
sec_bat_cable_work() detach/attach, sec_bat_temperature_check() with
usb_thermal_source (OVERHEATLIMIT on the USB NTC), sec_bat_swelling_check(),
sec_bat_swelling_fullcharged_check(), sec_bat_check_recharge(),
sec_bat_time_management(), sec_bat_calculate_safety_time(),
sec_bat_check_mix_temp(), sec_bat_check_wpc_temp(),
sec_bat_set_charging_current(); crownlte 4.9 DT values.

Expected kick per poll with an input: 4.9 charges (health GOOD, not
NOT_CHARGING, charging_block clear), the charger setting is within 4.9's
limits, plus this driver's documented differences:
  - swelling top-up only with the charger's CV <= 4150 mV (R3-S2);
  - after 4.9's full (charging_mode NONE): no kick only with G-CHG-RESTART
    open; closed, the charger's own termination runs (kick goes on), and
    the charger's own restart (CHG_DTLS 0x0-0x2) is the recharge;
  - 4.9's 2nd full = the charger's done state (CHG_DTLS 0x4) with
    VCELL >= 4250 mV.

Usage: kick49-test.py [--src TREE] [--seqs N] [--polls N] [--long N] [--seed S]
"""
import argparse
import os
import random
import re
import subprocess
import sys
import tempfile

DRV = "drivers/power/supply/max77705-ro-battery.c"
FUNCS = ("conv_chg_cc_ma", "conv_float_mv", "chg_dtls_status", "t49_event", "t49_off",
         "t49_set_status", "t49_set_charge", "t49_cisd_check", "t49_input_health", "t49_safety_step", "t49_recharge_due",
         "mx_kick_t49", "mx_kick_t49_limit",
         # int14 r4: G-CHG-RESTART open is the live behaviour; the restart
         # writes, the owed CHG-on and the wakeup source run here too (r5:
         # the CHG-on only after the kick check, the unbind rule)
         "mx_cnfg00_ok", "mx_chg_restart_on", "mx_chg_on_owed", "mx_chg_restart_gate",
         "mx_chg_restart_unbind", "mx_chg_restart", "mx_kick_ws")
RESTART_DEFS = ("MX_RESTART_CHG", "MX_ADDR_CHG", "CHG_REG_CNFG_00", "CHG_REG_CNFG_FIRST", "CHG_REG_DTLS_01",
                "CHG_REG_INT_OK", "CHG_REG_DTLS_00", "INT_OK_CHGIN", "INT_OK_WCIN",
                "MX_IN_UNKNOWN", "MX_IN_UNPLUGGED", "MX_IN_PLUGGED")
PROBE_CNFG00 = 0x15            # CHG (bit 0) and WDTEN set at probe in this harness
# per-poll injections (run(): {poll index: value}): value % 1000 = CHG-on
# writes that fail in this poll; + SAMPLE_FAIL: the sample fails (s NULL);
# + UNBIND: unbind after the poll; + KICK_DEAD: a permanent kick fault from
# this poll on (CNFG_06 changed); + KICK_LATE (chg-49 fix round 6): the fault
# comes after this poll, right before its unbind
SAMPLE_FAIL, UNBIND, KICK_DEAD = 1000, 2000, 4000
KICK_LATE = 2 * KICK_DEAD


def cut_func(text, name):
    m = re.search(r"^static [^\n]*\b%s\(" % name, text, re.M)
    if not m:
        sys.exit("kick49-test: %s not found" % name)
    i = text.index("{", m.end())
    depth = 0
    for j in range(i, len(text)):
        if text[j] == "{":
            depth += 1
        elif text[j] == "}":
            depth -= 1
            if depth == 0:
                return text[m.start():j + 1] + "\n"
    sys.exit("kick49-test: unbalanced %s" % name)


def build(src, tmp):
    text = open(os.path.join(src, DRV)).read()
    defs = []
    for l in text.splitlines():
        if re.match(r"#define\s+(T49_\w+|DTLS01_CHG|DTLS00_\w+|IN_DTLS_\w+|CNFG00_\w+|%s)\b" %
                    "|".join(RESTART_DEFS), l):
            defs.append(l)
    body = "".join(cut_func(text, n) for n in FUNCS)
    c = r"""
#include <stdio.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint64_t u64; typedef int64_t s64; typedef int8_t s8;
#define BIT(n) (1U << (n))
#define max(a, b) ((a) > (b) ? (a) : (b))
#define min(a, b) ((a) < (b) ? (a) : (b))
static u64 div_u64(u64 a, unsigned int b) { return a / b; }
static s64 div_s64(s64 a, int b) { return a / b; }
enum { POWER_SUPPLY_STATUS_UNKNOWN, POWER_SUPPLY_STATUS_CHARGING, POWER_SUPPLY_STATUS_DISCHARGING,
       POWER_SUPPLY_STATUS_NOT_CHARGING, POWER_SUPPLY_STATUS_FULL };
enum mx_cable { CABLE_NONE = 1, CABLE_USB = 4, CABLE_WIRELESS = 10 };
struct mx_ro {
	u8 t49_health, t49_status, t49_ev, t49_dcnt;
	bool t49_online, t49_swell, t49_block, t49_mix, t49_wpc_limit;
	bool t49_mode_none, t49_rechg, t49_rechg_edge, t49_stop_timer;
	s8 t49_disp;
	u8 t49_cisd_cnt;
	bool t49_cisd_ov, t49_vbatovlo;
	u8 t49_chg_mode;
	u64 t49_expired_ms, t49_prev_s, t49_poll_s;
	int siop;		/* chg-49: 4.9 siop_level (100 here; chg49-test varies it) */
	bool t49_cv_drop;	/* chg-49: 4.9's swelling float voltage state */
	bool t49_cont;		/* chg-49: the poll reached continue_monitor */
	bool c49_unsafe;	/* chg-49 fix round 1: no safe state (mx_kick_ws, restart unbind) */
	bool c49_latched;	/* chg-49 fix round 2: no recovery (mx_kick_ws) */
	bool c00_pending;	/* chg-49 fix round 3: CNFG_00 reference pending (mx_cnfg00_ok) */
	bool restart_en;
	/* G-CHG-RESTART, mx_chg_restart*(), mx_kick_ws() */
	u8 chg_cfg0[16];
	unsigned long writes, restarts, restart_fails;
	bool restart_off, stopping, kicking, kick_dead, kick_policy_stop;
	bool chg_reinit, chg_on_ok;
	u8 in_state;
	const char *kick_why;
	void *adap, *dev, *kick_ws;
};
struct mx_snap {
	u64 t_ms; int cable, vcell_mv, avgvcell_mv, input_ma, iavg_ma, capacity, vmax_uv;
	u8 cnfg00, cnfg02, cnfg04, dtls0, dtls1;
	bool present, valid;
	const char *in_fault;
};
""" + "\n".join(defs) + r"""
/* the charger registers behind the stubs: CNFG_00, CHG_DTLS and (int15 s6) the input */
static u8 fake_cnfg00, cur_dtls1, cur_int_ok, cur_dtls0;
static int fail_on, ws_held;
static unsigned long nwr, n_on;
#define dev_err(dev, ...) do { (void)(dev); } while (0)
#define dev_info(dev, ...) do { (void)(dev); } while (0)
#define dev_warn(dev, ...) do { (void)(dev); } while (0)
/*
 * int15 (request R1): the CNFG_00 lock shared with the USB-C boost. Checked:
 * never nested, never released unheld, held for every CNFG_00 write, free at
 * the end of every poll (abort() fails the run).
 */
static int cnfg00_locked;
static void exynos9810_max77705_chg_cnfg00_lock(void)
{
	if (cnfg00_locked)
		abort();
	cnfg00_locked = 1;
}
static void exynos9810_max77705_chg_cnfg00_unlock(void)
{
	if (!cnfg00_locked)
		abort();
	cnfg00_locked = 0;
}
static int mx_read_u8(struct mx_ro *m, u16 addr, u8 reg, u8 *v)
{
	(void)m; (void)addr;
	*v = reg == CHG_REG_DTLS_01 ? cur_dtls1 : reg == CHG_REG_CNFG_00 ? fake_cnfg00 :
	     reg == CHG_REG_INT_OK ? cur_int_ok : reg == CHG_REG_DTLS_00 ? cur_dtls0 : 0;
	return 0;
}
static int mx_chg_restart_write(void *adap, u8 cnfg00, bool on)
{
	(void)adap;
	if (!cnfg00_locked)
		abort();
	nwr++;
	n_on += on;
	if (on && fail_on > 0) {	/* injected: the CHG-on write fails */
		fail_on--;
		return -5;
	}
	fake_cnfg00 = on ? cnfg00 | MX_RESTART_CHG : cnfg00 & ~MX_RESTART_CHG;
	return 0;
}
static void __pm_stay_awake(void *ws) { (void)ws; ws_held = 1; }
static void __pm_relax(void *ws) { (void)ws; ws_held = 0; }
""" + body + r"""
int main(void)
{
	struct mx_ro m = { 0 };
	struct mx_snap s;
	long long t;
	int tb, tc, tu, cable, v, av, in, cc, cv, dtls, iavg, cap, lcd, vbus, present, gate, inj;

	while (scanf("%lld %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d", &t, &tb, &tc, &tu, &cable,
		     &v, &av, &in, &cc, &cv, &dtls, &iavg, &cap, &lcd, &vbus, &present, &gate, &inj) == 18) {
		const char *w = NULL, *l = NULL, *why;
		unsigned long r0, f0, w0, o0;
		int r, kicked, sfail, unbind, late = 0;
		bool cnfg_ok;

		if (cable == 0) {	/* new sequence: driver probe state */
			m = (struct mx_ro){ 0 };
			m.t49_expired_ms = T49_EXPIRED_MS;
			m.t49_disp = -1;
			m.siop = 100;
			m.restart_en = gate;
			m.chg_cfg0[CHG_REG_CNFG_00 - CHG_REG_CNFG_FIRST] = """ + str(PROBE_CNFG00) + r""";
			m.kick_ws = &m;
			fake_cnfg00 = """ + str(PROBE_CNFG00) + r""";
			fail_on = 0;
			ws_held = 0;
			continue;
		}
		s.t_ms = (u64)t * 1000; s.cable = cable; s.vcell_mv = v; s.avgvcell_mv = av;
		s.input_ma = in; s.iavg_ma = iavg; s.capacity = cap; s.vmax_uv = 5000000;
		s.cnfg02 = (u8)(cc / 50); s.dtls1 = (u8)dtls; s.cnfg04 = 0;
		s.cnfg00 = 0x15; s.dtls0 = (u8)((vbus << 5) | (vbus << 3)); s.present = present;
		s.valid = true; s.in_fault = NULL;
		for (r = 0; r < 256; r++)
			if (conv_float_mv((u8)r) == cv) { s.cnfg04 = (u8)r; break; }
		m.t49_disp = (s8)lcd;
		cur_dtls1 = (u8)dtls;
		/*
		 * int15 s6: the CHG-on input re-read. This harness decides the kick
		 * from its own 4.9 policy and does not model an unplug between the
		 * sample and the write, so the re-read sees the input still valid
		 * (behaviour as before s6); the race is tested by
		 * bat-chg-on-unplug-test.py.
		 */
		cur_dtls0 = (u8)((3 << 5) | (3 << 3));
		cur_int_ok = INT_OK_CHGIN | INT_OK_WCIN;
		if (inj >= """ + str(KICK_DEAD) + r""") {
			inj -= """ + str(KICK_DEAD) + r""";
			late = inj >= """ + str(KICK_DEAD) + r""";	/* KICK_LATE: after this poll */
			if (late) {
				inj -= """ + str(KICK_DEAD) + r""";
			} else {
				m.kick_dead = true;
				m.kick_why = "CNFG_06 bits 7:2 changed by the kick";
			}
		}
		unbind = inj >= """ + str(UNBIND) + r""";
		if (unbind)
			inj -= """ + str(UNBIND) + r""";
		sfail = inj >= """ + str(SAMPLE_FAIL) + r""";
		if (sfail)
			inj -= """ + str(SAMPLE_FAIL) + r""";
		fail_on = inj;			/* CHG-on writes failing in this poll */
		r0 = m.restarts; f0 = m.restart_fails; w0 = nwr; o0 = n_on;
		/*
		 * mx_kick_supervise(): mx_kick_check() (the 4.9 policy, then CNFG_00 and
		 * the limits), mx_chg_restart_gate() (the owed CHG-on), the kick and
		 * mx_chg_restart(), mx_kick_ws()
		 */
		m.kick_policy_stop = false;
		if (m.kick_dead) {
			why = m.kick_why;
		} else if (sfail) {
			why = "FG/charger read failed";
		} else {
			w = mx_kick_t49(&m, &s, tb, tc, tu);
			l = mx_kick_t49_limit(&m, &s);
			cnfg_ok = mx_cnfg00_ok(&m, fake_cnfg00);
			why = w ? w : cable == CABLE_NONE ? "no input" : !cnfg_ok ? "CNFG_00/02/04 changed since probe" : l;
			m.kick_policy_stop = w ? true : cable != CABLE_NONE && cnfg_ok && l != NULL;
		}
		why = mx_chg_restart_gate(&m, sfail ? NULL : &s, why);
		kicked = !why;
		m.kicking = kicked;
		if (!kicked)
			m.kick_why = why;
		if (kicked)
			mx_chg_restart(&m);
		mx_kick_ws(&m, sfail ? NULL : &s);
		if (late) {			/* chg-49 fix round 6: between the poll and its unbind */
			m.kick_dead = true;
			m.kick_why = "CNFG_06 bits 7:2 changed by the kick";
		}
		if (unbind)
			mx_chg_restart_unbind(&m);
		if (cnfg00_locked)
			abort();
		printf("%d %d %lu %lu %lu %lu %d %d %llu %s\n", !w && !l, kicked, m.restarts - r0,
		       m.restart_fails - f0, nwr - w0, n_on - o0, fake_cnfg00, ws_held,
		       (unsigned long long)m.t49_expired_ms, w ? w : l ? l : "-");
	}
	return 0;
}
"""
    cf = os.path.join(tmp, "k49.c")
    open(cf, "w").write(c)
    exe = os.path.join(tmp, "k49")
    r = subprocess.run(["cc", "-O1", "-Wall", "-Werror", "-Wno-unused-function", "-o", exe, cf],
                       capture_output=True, text=True)
    if r.returncode:
        sys.exit("kick49-test: build failed\n" + r.stderr)
    return exe


# ---- 4.9 model (sec_battery.c, crownlte eur_open DT), 0.1 C, mA, mV, ms
NONE, USB, WL = 1, 4, 10
LOW_SW, HIGH_SW, LOW_TEMP = 0x10, 0x20, 0x80
SW_MODE = LOW_SW | HIGH_SW | LOW_TEMP
EXPIRED, RECHG_EXPIRED, STD_CURR, FLOAT = 10800 * 1000, 5400 * 1000, 2850, 4350


class Sec49:
    """4.9 sec_battery.c, one attribute per 4.9 variable (battery->X, cisd.X),
    crownlte DT values; written from the 4.9 source, not from the driver"""

    def __init__(self, gate):
        self.gate = gate               # G-CHG-RESTART (driver-side difference only)
        self.cable_type = NONE
        self.status = "DISCHARGING"
        self.health = "GOOD"
        self.charging_mode = "NONE"
        self.charger_mode = "CHARGING"
        self.charging_block = False
        self.swelling_mode = 0         # 0 NONE, 1 CHARGING, 2 FULL
        self.current_event = 0
        self.mix_limit = False
        self.chg_limit = False
        self.is_recharging = False
        self.is_vbatovlo = False
        self.expired_time = EXPIRED
        self.prev_safety_time = 0
        self.discharging_cnt = 0       # static in sec_bat_calculate_safety_time()
        self.stop_timer = False
        self.polling_count = 1
        self.ab_vbat_check_count = 0   # cisd.ab_vbat_check_count
        self.cisd_over_voltage = False  # cisd.state & CISD_STATE_OVER_VOLTAGE
        # chg-49: battery->siop_level and the charger's float voltage as
        # 4.9 writes it (VOLTAGE_MAX): 4350, the swelling 4150
        self.siop = 100
        self.float_voltage = FLOAT

    def set_ev(self, val, mask):       # sec_bat_set_current_event()
        self.current_event = (self.current_event & ~mask) | val

    def set_charging_status(self, st):  # sec_battery.c:1140
        if st == "CHARGING" and self.siop != 100:
            self.stop_timer = True                 # :1145-1147
        if st in ("NOT_CHARGING", "DISCHARGING"):
            self.expired_time = EXPIRED
            self.prev_safety_time = 0
        self.status = st

    def set_charge(self, mode):        # sec_battery.c:943-1000
        self.charger_mode = mode
        self.charging_block = mode != "CHARGING"
        if mode != "CHARGING":
            self.ab_vbat_check_count = 0          # :993

    def vbat_ovp(self):                # POWER_SUPPLY_EXT_PROP_VBAT_OVP, :4360
        if self.status != "DISCHARGING":
            self.is_vbatovlo = True
            self.is_recharging = False
            self.charging_mode = "NONE"
            self.health = "VBAT_OVP"
            self.set_charging_status("NOT_CHARGING")
            self.set_charge("CHARGING_OFF")

    def cisd_check(self, v):           # sec_cisd.c:40-148
        if self.status in ("CHARGING", "FULL"):
            self.ab_vbat_check_count = self.ab_vbat_check_count + 1 if v > 4400 else 0
            if self.ab_vbat_check_count >= 2 and not self.cisd_over_voltage:
                self.vbat_ovp()
                self.cisd_over_voltage = True
        elif self.status == "NOT_CHARGING":
            self.ab_vbat_check_count = self.ab_vbat_check_count + 1 if v > 4400 else 0
            if self.ab_vbat_check_count >= 2 and not self.cisd_over_voltage:
                self.cisd_over_voltage = True

    def detach(self):                  # sec_bat_cable_work(), :3960-4031
        self.charging_mode = "NONE"
        self.is_recharging = False
        self.ab_vbat_check_count = 0
        self.cisd_over_voltage = False
        self.set_charging_status("DISCHARGING")
        self.chg_limit = False
        self.mix_limit = False
        self.health = "GOOD"
        self.is_vbatovlo = False
        self.set_charge("CHARGING_OFF")
        self.swelling_mode = 0         # no-charge cable: swelling NONE (:3914)
        self.float_voltage = FLOAT     # :3914-3920 restore the float voltage

    def attach(self):                  # sec_bat_cable_work(), :4041-4076, :4146
        ok = not self.is_vbatovlo and (not self.charging_block or not self.swelling_mode)
        if ok:
            self.charging_mode = "1ST"
            self.set_charging_status("FULL" if self.status == "FULL" else "CHARGING")
        if not self.is_vbatovlo:
            self.health = "GOOD"
        if ok:
            self.set_charge("CHARGING")
        self.polling_count = 1

    def poll(self, t, tb, tc, tu, cable, v, av, inp, cc, cv, dtls, iavg, cap, lcd, vbus=3, present=1, chg_on=True):
        self.rechg_event = False       # sec_bat_check_recharge() fired: 4.9 sets CHG again
        self.cont_ran = False          # chg-49: continue_monitor -> sec_bat_set_charging_current()
        lcd = lcd != 0                 # lcd_status; unknown (-1): on
        if cable != self.cable_type:
            if cable == NONE:
                self.detach()
            elif self.cable_type == NONE:
                self.attach()
            self.cable_type = cable
        if cable == NONE:
            # monitor while DISCHARGING: cisd nothing; the swelling check resets
            self.swelling_mode = 0
            self.set_ev(0, SW_MODE)
            return None
        wl = cable == WL
        full_poll = self.polling_count == 1
        self.polling_count = 1 if self.polling_count >= 3 else self.polling_count + 1
        self.cisd_check(v)             # sec_bat_get_battery_info()
        if not self.battery_cable_check(present):
            return self.cont(t, tb, tc, wl, inp, cc, cv, iavg, lcd)
        if not self.voltage_check(v, dtls, vbus, wl, chg_on):
            return self.cont(t, tb, tc, wl, inp, cc, cv, iavg, lcd)
        if not full_poll:              # skip_current_monitor
            return self.result(wl, cc, cv, inp)
        if not self.time_management():
            return self.cont(t, tb, tc, wl, inp, cc, cv, iavg, lcd)
        if not self.temperature_check(tb, tu, wl, cap, v):
            return self.cont(t, tb, tc, wl, inp, cc, cv, iavg, lcd)
        self.swelling_check(tb, v)
        if self.swelling_mode and not self.charging_block:
            # sec_bat_swelling_fullcharged_check(): charger status FULL (0x3/0x4)
            if dtls in (3, 4):
                self.swelling_full_cnt_done(v)
        else:
            self.fullcharged_check(v, dtls, cap)
        return self.cont(t, tb, tc, wl, inp, cc, cv, iavg, lcd)

    def swelling_full_cnt_done(self, v):
        self.charging_mode = "NONE"
        self.is_recharging = False
        self.swelling_mode = 2
        self.set_charge("CHARGING_OFF")
        self.expired_time = EXPIRED
        self.prev_safety_time = 0

    def fullcharged_check(self, v, dtls, cap):
        if self.charging_mode == "NONE" or self.status == "NOT_CHARGING":
            return
        if dtls == 4 and v >= 4250 and cap >= 100:     # the 2nd full = the charger's done
            self.set_charging_status("FULL")
            self.charging_mode = "NONE"
            self.is_recharging = False
            self.set_charge("CHARGING_OFF")

    def battery_cable_check(self, present):     # :1190
        if not present:
            self.health = "UNSPEC_FAILURE"
            if self.status != "DISCHARGING":
                self.set_charging_status("NOT_CHARGING")
                self.set_charge("BUCK_OFF")
            return False
        if self.health == "UNSPEC_FAILURE":
            self.health = "GOOD"
            if self.status == "NOT_CHARGING":
                self.set_charging_status("CHARGING")
                if not self.swelling_mode:
                    self.set_charge("CHARGING")
        return True

    def voltage_check(self, v, dtls, vbus, wl, chg_on=True):  # :1460-1505
        if not (self.status == "FULL" and self.charging_mode == "NONE") and \
                self.health in ("GOOD", "OVERVOLTAGE", "UNDERVOLTAGE"):
            if vbus == 2:
                h = "OVERVOLTAGE"
            elif not wl and vbus <= 1 and (((dtls & 8) and chg_on) or self.health == "UNDERVOLTAGE"):
                h = "UNDERVOLTAGE"     # chg_on: CNFG_00 buck and charger on (chg49-test: sampled)
            else:
                h = "GOOD"
            if h != self.health:       # sec_bat_ovp_uvlo_result()
                self.health = h
                if h == "GOOD":
                    self.set_charging_status("CHARGING")
                    self.charging_mode = "1ST"
                    if not self.swelling_mode:
                        self.set_charge("CHARGING")
                else:
                    self.set_charging_status("NOT_CHARGING")
                    self.set_charge("CHARGING_OFF")
                    self.charging_mode = "NONE"
                    self.is_recharging = False
                return False
        if self.check_recharge(v, dtls):
            self.rechg_event = True
            self.charging_mode = "1ST"
            self.is_recharging = True
            if not self.swelling_mode:
                self.set_charge("CHARGING")
            return False
        return True

    def check_recharge(self, v, dtls):
        if self.swelling_mode:
            return False
        if self.status == "CHARGING" and self.charging_mode == "NONE":
            return True                            # NOTIMEFULL
        if self.status == "FULL" and self.charging_mode == "NONE":
            rv = FLOAT - 150 if self.current_event & LOW_TEMP else 4280
            due = v <= rv if self.gate else dtls <= 2
            if due:
                self.expired_time = RECHG_EXPIRED
                self.prev_safety_time = 0
                return True
        return False

    def time_management(self):
        if self.charging_block:                    # charging_start_time == 0
            return True
        if self.status in ("CHARGING", "FULL") and self.expired_time == 0:
            self.charging_mode = "NONE"
            self.health = "SAFETY_TIMER_EXPIRE"
            self.set_charging_status("NOT_CHARGING")
            self.is_recharging = False
            self.set_charge("CHARGING_OFF")
            return False
        return True

    def temperature_check(self, t, tu, wl, cap, v):
        if self.health not in ("GOOD", "OVERHEAT", "COLD", "OVERHEATLIMIT"):
            return False
        hi, hrec, lo, lrec = (450, 400, 0, 50) if wl else (500, 450, 0, 50)
        pre = self.health
        if tu >= 800:
            if self.health != "OVERHEATLIMIT":
                self.health = "OVERHEATLIMIT"
        elif tu > 750 and self.health == "OVERHEATLIMIT":
            pass
        elif t >= hi:
            if self.health != "OVERHEAT":
                self.health = "OVERHEAT"
        elif lrec <= t <= hrec:
            if self.health in ("OVERHEAT", "OVERHEATLIMIT", "COLD"):
                self.health = "OVERHEAT" if (self.health == "OVERHEATLIMIT" and t > hrec) else "GOOD"
        elif t <= lo:
            if self.health != "COLD":
                self.health = "COLD"
        if self.health != "GOOD":
            if self.health != pre:                 # health_change
                self.set_charging_status("NOT_CHARGING")
                self.set_charge("CHARGING_OFF" if self.health == "COLD" else "BUCK_OFF")
                return False
            if self.health in ("OVERHEAT", "OVERHEATLIMIT") and \
                    self.charger_mode == "BUCK_OFF" and v < 4150:
                self.set_charge("CHARGING_OFF")
            return True                            # swelling check with NOT_CHARGING
        if self.status == "NOT_CHARGING":          # recovered
            self.set_charging_status("FULL" if cap >= 100 else "CHARGING")
            if t > 390 or t < 100:
                self.swelling_mode = 1
                self.set_charge("BUCK_OFF")
                if t > 390:
                    self.set_ev(HIGH_SW, HIGH_SW)
                elif t < 100:
                    self.set_ev(LOW_SW, LOW_SW)
            else:
                self.float_voltage = FLOAT         # :2096-2100 "restore 4.4V float voltage"
                if self.status == "FULL" and self.charging_mode == "NONE":
                    self.set_charge("CHARGING_OFF")
                else:
                    self.set_charge("CHARGING")
                if t <= 150 or (t < 200 and pre == "COLD"):
                    self.set_ev(LOW_TEMP, SW_MODE)
            return False
        return True

    def swelling_check(self, t, v):
        if self.status in ("DISCHARGING", "NOT_CHARGING"):
            self.swelling_mode = 0
            self.set_ev(0, SW_MODE)
            return
        en_swelling = en_rechg = False
        if not self.swelling_mode:
            if t >= 410 or t <= 50:
                self.swelling_mode = 1
                self.set_charge("BUCK_OFF")
                if t >= 410:
                    self.set_ev(HIGH_SW, SW_MODE)
                elif t <= 50:
                    self.set_ev(LOW_SW, SW_MODE)
                en_swelling = True
            elif t <= 150 and not (self.current_event & LOW_TEMP):
                self.set_ev(LOW_TEMP, LOW_TEMP)
            elif t >= 200 and (self.current_event & LOW_TEMP):
                self.set_ev(0, LOW_TEMP)
        if self.swelling_mode:
            if 100 <= t <= 390:
                self.swelling_mode = 0
                self.charging_mode = "1ST"
                if t <= 150 or (t < 200 and (self.current_event & LOW_SW)):
                    self.set_ev(LOW_TEMP, SW_MODE)
                else:
                    self.set_ev(0, SW_MODE)
                self.set_charge("CHARGING")
                self.float_voltage = FLOAT         # :1615-1618
            elif v < 4000 and self.charging_block:
                self.charging_mode = "1ST"
                en_rechg = True
                self.float_voltage = 4150          # :1629-1632, before CHARGING
                self.set_charge("CHARGING")
                if t < 100:
                    self.set_ev(LOW_SW, SW_MODE)
                elif t > 390:
                    self.set_ev(HIGH_SW, SW_MODE)
        if en_swelling and not en_rechg:
            self.expired_time = EXPIRED
            self.prev_safety_time = 0

    def cont(self, t, tb, tc, wl, inp, cc, cv, iavg, lcd):
        """continue_monitor: sec_bat_set_charging_current(), the safety time"""
        self.cont_ran = True
        if not wl:
            # sec_bat_check_mix_temp(): only at siop_level >= 100
            self.mix_limit = self.siop >= 100 and \
                ((not self.mix_limit and tb >= 420 and tc >= 500) or (self.mix_limit and tb > 390))
            self.chg_limit = False
        else:
            self.mix_limit = False
            self.chg_limit = (not self.chg_limit and tb >= 380) or (self.chg_limit and tb > 360)
        if not self.charging_block:
            self.calculate_safety_time(t, inp, cc, iavg, lcd)
        return self.result(wl, cc, cv, inp)

    def calculate_safety_time(self, t, inp, cc, iavg, lcd):
        expired = self.expired_time
        input_power = inp * 5 * 1000
        charging_power = cc * FLOAT
        self.discharging_cnt = self.discharging_cnt + 1 if iavg < 0 else 0
        if self.discharging_cnt >= 5:
            self.expired_time = EXPIRED
            self.prev_safety_time = 0
            self.discharging_cnt = 0
            return
        elif lcd and self.stop_timer:
            self.prev_safety_time = 0
            return
        if self.prev_safety_time == 0:
            self.prev_safety_time = t
        if input_power > charging_power:
            curr = cc
        else:
            curr = input_power // FLOAT
            curr = curr * 9 // 10
        if lcd and not self.stop_timer:
            self.stop_timer = True
        elif not lcd and self.stop_timer:
            self.stop_timer = False
        if curr == 0:
            return
        expired = expired * STD_CURR // curr
        el = (t - self.prev_safety_time) * 1000
        expired = 0 if expired <= el else expired - el
        self.expired_time = expired * curr // STD_CURR
        self.prev_safety_time = t

    def result(self, wl, cc, cv, inp):
        """(kick expected, expired_time)"""
        on = (self.health == "GOOD" and self.status != "NOT_CHARGING" and
              (not self.charging_block or
               (self.charging_mode == "NONE" and not self.swelling_mode and not self.gate)))
        if self.swelling_mode and not self.charging_block and cv > 4150:
            on = False                             # R3-S2: no swelling top-up without CV 4150
        if on:
            cap = None
            if self.current_event & LOW_SW:
                cap = 950
            elif self.current_event & HIGH_SW:
                cap = 950 if wl else 1400
            elif self.current_event & LOW_TEMP:
                cap = 950
            if cap is not None and cc > cap:
                on = False
            if self.mix_limit and inp > 425:
                on = False
            if self.chg_limit and inp > 600:
                on = False
        return on, self.expired_time


def run(exe, seqs, strict_restart=True):
    """seqs: (gate, seq) or (gate, seq, {poll index: CHG-on failures to inject}).
    Returns (bad, out, recs); recs: per poll (kicked, restarts, fails, writes,
    cnfg00, ws_held, model rechg_event).

    G-CHG-RESTART properties (int14 r4: open in every DTB), every poll:
      closed: no restart write ever;
      open (no injected failure): a kick restarts exactly when CHG_DTLS is
        0x08/0x0B or a 4.9 recharge (sec_bat_check_recharge(): 4.9 sets CHG
        again) is pending since the last restart and the last unplug; a
        restart is 2 writes (CHG off, CHG on), CNFG_00 is its probe value
        after every poll, no write without a kick: no restart write in
        normal charging."""
    lines, want = [], []
    for item in seqs:
        gate, seq = item[0], item[1]
        inj = item[2] if len(item) > 2 else {}
        lines.append(" ".join(["0"] * 16 + [str(int(gate)), "0"]))
        b = Sec49(gate)
        # the driver skips its policy from a failed sample or a kick fault on
        stop_cmp = min([i for i, v in inj.items() if v % UNBIND >= SAMPLE_FAIL or v % KICK_LATE >= KICK_DEAD]
                       + [i + 1 for i, v in inj.items() if v >= KICK_LATE]
                       + [len(seq)])
        dead = False
        for i, p in enumerate(seq):
            r = b.poll(*p)
            v = inj.get(i, 0)
            dead = dead or v % KICK_LATE >= KICK_DEAD
            lines.append(" ".join(str(int(x)) for x in p) + " %d %d" % (gate, v))
            want.append((p, r, gate, b.rechg_event, bool(inj), i == 0, i >= stop_cmp,
                         v % UNBIND >= SAMPLE_FAIL or dead, (v % KICK_DEAD) >= UNBIND))
            dead = dead or v >= KICK_LATE
    out = subprocess.run([exe], input="\n".join(lines) + "\n", capture_output=True,
                         text=True, check=True).stdout.splitlines()
    assert len(out) == len(want), (len(out), len(want))
    bad, recs = [], []
    pending = False
    for (p, r, gate, ev, injected, first, nocmp, nopol, unbind), o in zip(want, out):
        got, kicked, rs, rf, nw, non, cnfg, ws, exp_ms, why = o.split(" ", 9)
        kicked, rs, rf, nw, non, cnfg, ws = (int(kicked), int(rs), int(rf), int(nw), int(non),
                                              int(cnfg), int(ws))
        recs.append((kicked, rs, rf, nw, cnfg, ws, ev, non))
        if first:
            pending = False
        dtls, cable = p[10], p[4]
        # Sol R4-S1 invariant: no CHG-on write in a poll where 4.9 has charging
        # off (no kick); at an unbind too (chg-49 fix round 6, Sol R6-S1: as 4.9,
        # which clears CHG at remove/shutdown; no exception for an absent input)
        charge_ok = r is not None and r[0] and not nopol
        if non and not charge_ok:
            bad.append((p, "CHG-on write (%d) in a poll where 4.9 has charging off (%s)" %
                        (non, "no input" if r is None else "kick %s" % r[0])))
        if nocmp:
            if not gate and (rs or rf or nw):
                bad.append((p, "G-CHG-RESTART closed: restart writes %d" % nw))
            continue
        if r is None:
            if got != "1":
                bad.append((p, "no input: driver stops (%s)" % why))
        else:
            on, model_ms = r
            if bool(int(got)) != on or int(exp_ms) != model_ms:
                bad.append((p, "4.9 %s (timer %d ms), driver %s (timer %s ms; %s)" %
                            ("kick" if on else "no kick", model_ms,
                             "kicks" if got == "1" else "stops", exp_ms, why)))
        if not gate:
            if rs or rf or nw:
                bad.append((p, "G-CHG-RESTART closed: restart writes %d (restarts %d, fails %d)" % (nw, rs, rf)))
            continue
        if cable == NONE:
            pending = False             # the detach clears the recharge edge
        pending = pending or ev
        if injected or not strict_restart:
            continue
        due = bool(kicked) and (dtls in (0x08, 0x0b) or pending)
        if due:
            pending = False
        if rs != int(due) or rf or nw != 2 * int(due) or cnfg != PROBE_CNFG00:
            bad.append((p, "G-CHG-RESTART open: restart %s expected (kicked %d, CHG_DTLS %x, 4.9 recharge "
                        "pending %s), driver restarts %d fails %d writes %d CNFG_00 %02x" %
                        ("one" if due else "none", kicked, dtls, ev or due, rs, rf, nw, cnfg)))
    return bad, out, recs


def P(t, tb, tc=None, tu=None, cable=USB, v=3940, av=None, inp=450, cc=450, cv=4350,
      dtls=1, iavg=300, cap=60, lcd=0, vbus=3, present=1):
    return (t, tb, tb if tc is None else tc, tb if tu is None else tu, cable, v,
            v if av is None else av, inp, cc, cv, dtls, iavg, cap, lcd, vbus, present)


def seqt(points, t0=1000):
    """points: list of dicts/kwargs per poll, 10 s apart"""
    return [P(t0 + 10 * i, **k) for i, k in enumerate(points)]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", default=".")
    ap.add_argument("--seqs", type=int, default=3000)
    ap.add_argument("--polls", type=int, default=400)
    ap.add_argument("--long", type=int, default=60)
    ap.add_argument("--seed", type=int, default=49)
    a = ap.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        exe = build(a.src, tmp)
        fails = 0

        def check(name, gate, seq, exp_kicks, inj=None, post=None):
            """the 4.9 model against the driver with both G-CHG-RESTART
            values (int14 r4: open is the live one); exp_kicks and post
            (restart records -> error or None) for @gate"""
            nonlocal fails
            b = Sec49(gate)
            model = [b.poll(*p) for p in seq]
            model = [None if r is None else r[0] for r in model]
            errs = [] if exp_kicks is None or model == exp_kicks else \
                ["expected %s\n  4.9 model %s" % (exp_kicks, model)]
            for g in (gate, not gate):
                bad, out, recs = run(exe, [(g, seq, inj or {})])
                if bad:
                    errs.append("gate %s: %s; driver %s" % ("open" if g else "closed", bad[:3],
                                                            [o.split(" ", 8)[8] for o in out][:40]))
                if g == gate and post:
                    e = post(recs)
                    if e:
                        errs.append("gate %s: %s" % ("open" if g else "closed", e))
            print("%s %s (gate %s; also run with the gate %s)" %
                  ("FAIL" if errs else "PASS", name, "open" if gate else "closed",
                   "closed" if gate else "open"))
            if errs:
                fails += 1
                for e in errs:
                    print("  " + e)

        N = 9
        check("i13fix trial: batt 35.0 C, charger NTC 44.8 C, USB 450 mA: kicks", False,
              seqt([dict(tb=350, tc=448, tu=360)] * N), [True] * N)
        check("charger NTC alone up to 70.0 C: kicks", False,
              seqt([dict(tb=350, tc=c, tu=360) for c in range(400, 701, 50)]), [True] * 7)
        # R3-S1: the USB connector NTC
        check("R3-S1: batt 35.0 C, USB 85.0 C: OVERHEATLIMIT, stop; USB 76.0 C kept; USB 74.0 C recovers",
              False,
              seqt([dict(tb=350, tu=360)] * 3 + [dict(tb=350, tu=850)] * 3 + [dict(tb=350, tu=760)] * 3
                   + [dict(tb=350, tu=740)] * 3),
              [True] * 3 + [False] * 6 + [True] * 3)
        check("R3-S1: USB 81.0 C with batt 47.0 C, USB back to 70.0 C: stays off until batt <= 45.0 C",
              False,
              seqt([dict(tb=470, tu=810)] * 3 + [dict(tb=470, tu=700)] * 3 + [dict(tb=440, tu=700)] * 3),
              [False] * 6 + [False, False, False])
        check("R3-S1: battery 85.0 C alone is OVERHEAT (not the USB rule), back at 45.0 C",
              False,
              seqt([dict(tb=850, tu=360)] * 3 + [dict(tb=380, tu=360)] * 3),
              [False] * 3 + [True] * 3)
        # R3-S2: swelling top-up needs CV <= 4150 mV
        check("R3-S2: 42.0 C, VCELL 3990 mV, CV 4350 mV: no top-up", False,
              seqt([dict(tb=350)] * 3 + [dict(tb=420, v=3990)] * 6), [True] * 3 + [False] * 6)
        check("R3-S2: same with CV 4150 mV: top-up until the charger reports full", False,
              seqt([dict(tb=350)] * 3 + [dict(tb=420, v=3990, cv=4150)] * 3
                   + [dict(tb=420, v=4140, cv=4150, dtls=3)] * 3 + [dict(tb=420, v=4100, cv=4150, dtls=4)] * 3),
              [True] * 6 + [False] * 6)
        check("41.0 C swelling off, 39.0 C on again", False,
              seqt([dict(tb=409, v=4100)] * 3 + [dict(tb=410, v=4100)] * 3 + [dict(tb=391, v=4100)] * 3
                   + [dict(tb=390, v=4100)] * 3),
              [True] * 3 + [False] * 6 + [True] * 3)
        check("cold tier: 15.0 C with CC 1000 mA stops, 20.0 C resumes", False,
              seqt([dict(tb=200, cc=1000)] * 3 + [dict(tb=150, cc=1000)] * 3 + [dict(tb=200, cc=1000)] * 3),
              [True] * 3 + [False] * 3 + [True] * 3)
        check("unplug in swelling, replug at 40.0 C: charges", False,
              seqt([dict(tb=420, v=4100)] * 3 + [dict(tb=400, cable=NONE, inp=0)] + [dict(tb=400, v=4100)] * 3),
              [False] * 3 + [None] + [True] * 3)
        # full and recharge
        full = ([dict(tb=300, v=4320, dtls=2, cap=97)] * 3 + [dict(tb=300, v=4330, dtls=4, cap=100)] * 3
                + [dict(tb=300, v=4290, dtls=4, cap=100)] * 3 + [dict(tb=300, v=4270, dtls=4, cap=99)] * 3)
        check("full, gate closed: the charger's termination, kick goes on", False, seqt(full), [True] * 12)
        check("full, gate open: stop at 4.9's full, recharge at VCELL <= 4280 mV", True, seqt(full),
              [True] * 3 + [False] * 6 + [True] * 3)
        # safety timer: 3 h at 2850 mA = 19 h at 450 mA (68400 s = 6840 polls)
        long_off = seqt([dict(tb=300)] * 7000)
        b = Sec49(False)
        r = [b.poll(*p)[0] for p in long_off]
        first_off = r.index(False) if False in r else None
        check("safety timer: 450 mA, screen off, never full: expires after 19 h (poll %s)" % first_off,
              False, long_off, None)
        if first_off is None or not (6830 <= first_off <= 6850):
            fails += 1
            print("FAIL safety timer did not expire at ~6840 polls: %s" % first_off)
        check("safety timer: screen on stands still (7000 polls)", False,
              seqt([dict(tb=300, lcd=1)] * 7000), [True] * 7000)
        check("safety timer: discharging 5 full polls restarts it (7000 polls)", False,
              seqt([dict(tb=300, iavg=(-100 if (i % 3000) < 15 else 300)) for i in range(7000)]),
              [True] * 7000)

        def first_off(seq, start=0):
            b = Sec49(False)
            r = [b.poll(*p) for p in seq]
            ks = [x is not None and x[0] for x in r]
            return next((i for i in range(start, len(ks)) if not ks[i]), None)

        # R4-S4: a temperature stop restores the safety timer (sec_battery.c:1163)
        used = [dict(tb=300)] * 5400                     # 15 h at 450 mA, screen off
        hot = [dict(tb=500)] * 6                         # overheat stop
        after = [dict(tb=300)] * 7200                    # 20 h more
        seq = seqt(used + hot + after)
        f = first_off(seq, 5400 + 6)
        check("R4-S4: 15 h used, overheat stop, recovery: a fresh 19 h (expiry at poll %s)" % f,
              False, seq, None)
        if f is None or f < 5400 + 6 + 6800:
            fails += 1
            print("FAIL R4-S4: the timer expired %s polls after the recovery (4.9: ~6840)" %
                  (None if f is None else f - 5406))
        for name, stop in (("cold", dict(tb=-10)), ("swelling (no top-up)", dict(tb=420, v=4100)),
                           ("input undervoltage", dict(tb=300, vbus=1, dtls=8)),
                           ("input overvoltage", dict(tb=300, vbus=2)),
                           ("battery missing", dict(tb=300, present=0))):
            seq = seqt(used + [stop] * 6 + after)
            f = first_off(seq, 5400 + 6)
            ok = f is not None and f >= 5400 + 6 + 6700
            check("R4-S4 audit: %s after 15 h restores the timer (expiry %s polls later)" %
                  (name, None if f is None else f - 5406), False, seq, None)
            if not ok:
                fails += 1
                print("FAIL R4-S4 audit: %s" % name)
        check("R4-S4 audit: CISD VCELL > 4400 mV twice: off until unplug, then charges", False,
              seqt([dict(tb=300)] * 3 + [dict(tb=300, v=4420)] * 2 + [dict(tb=300, v=4300)] * 6
                   + [dict(tb=300, cable=NONE, inp=0)] + [dict(tb=300, v=4300)] * 3),
              [True] * 4 + [False] * 7 + [None] + [True] * 3)
        # R5-S7: one high sample before unplug, one after: no latch (4.9 resets at the detach)
        check("R5-S7: VCELL > 4400 mV once, unplug, once again: no latch", False,
              seqt([dict(tb=300)] * 3 + [dict(tb=300, v=4420)] + [dict(tb=300, cable=NONE, inp=0)]
                   + [dict(tb=300, v=4420)] + [dict(tb=300, v=4300)] * 4),
              [True] * 4 + [None] + [True] * 5)
        # R5-S8: two high samples while NOT_CHARGING set the CISD state only; the
        # recovery then never latches until unplug; after unplug it latches again
        s8 = ([dict(tb=300)] * 3 + [dict(tb=500)] * 3              # overheat (BUCK_OFF)
              + [dict(tb=500, v=4420)] * 3                         # 2 high samples: CISD state
              + [dict(tb=300, v=4300)] * 3                         # recovery: charging
              + [dict(tb=300, v=4420)] * 6                         # high again: no stop (4.9)
              + [dict(tb=300, cable=NONE, inp=0)]                  # unplug clears the state
              + [dict(tb=300, v=4420)] * 3)                        # latches again
        check("R5-S8: CISD state set while NOT_CHARGING, recovery, high VCELL: charging goes on",
              False, seqt(s8), [True] * 3 + [False] * 6 + [True] * 9 + [None] + [True, False, False])
        # audit: the count restarts with every charging-off (sec_bat_set_charge(), :993)
        check("R5 audit: high sample with the swelling stop (BUCK_OFF zeroes the count), one more: no latch",
              False,
              seqt([dict(tb=300)] * 3 + [dict(tb=420, v=4420)] * 2 + [dict(tb=420, v=4300)]
                   + [dict(tb=380, v=4300)] * 3),
              [True] * 3 + [False] * 3 + [True] * 3)
        check("R5 audit: overheat below 4150 mV: 4.9's BUCK_OFF -> CHARGING_OFF, recovery",
              False,
              seqt([dict(tb=300)] * 3 + [dict(tb=510, v=4100)] * 6 + [dict(tb=300, v=4100)] * 3),
              [True] * 3 + [False] * 6 + [True] * 3)
        check("R5 audit: VBAT_OVP restores the safety timer and ends a recharge; unplug clears it",
              True,
              seqt([dict(tb=300, v=4330, dtls=4, cap=100)] * 3 + [dict(tb=300, v=4270, dtls=4, cap=99)] * 3
                   + [dict(tb=300, v=4420)] * 3 + [dict(tb=300, cable=NONE, inp=0)]
                   + [dict(tb=300, v=4100)] * 3),
              [False] * 3 + [True] * 3 + [True, False, False] + [None] + [True] * 3)

        # R4-S5: the display state
        check("R4-S5: slow charge, screen on for 40 h: no expiry", False,
              seqt([dict(tb=300, cc=450, inp=450, iavg=50, lcd=1)] * 14400), [True] * 14400)
        check("R4-S5: display state unknown for 40 h (no display power control): no expiry", False,
              seqt([dict(tb=300, lcd=-1)] * 14400), [True] * 14400)
        seq = seqt([dict(tb=300, lcd=1)] * 6000 + [dict(tb=300, lcd=0)] * 7000)
        f = first_off(seq)
        check("R4-S5: 17 h screen on, then off: expiry ~19 h after the screen off (poll %s)" % f,
              False, seq, None)
        if f is None or not (6000 + 6820 <= f <= 6000 + 6860):
            fails += 1
            print("FAIL R4-S5: expiry at %s" % f)

        # int14 r4: G-CHG-RESTART open is the live behaviour (owner 2026-11-15).
        # The full stop / recharge path and every recovery, with the restart
        # writes of the driver's own mx_chg_restart*() on stub registers.
        def restarts_at(want_polls, writes=None):
            def post(recs):
                got = [i for i, r in enumerate(recs) if r[1]]
                nw = sum(r[3] for r in recs)
                if got != want_polls or (writes is not None and nw != writes):
                    return "restarts at polls %s (want %s), %d writes (want %s)" % (
                        got, want_polls, nw, writes if writes is not None else 2 * len(want_polls))
                if any(r[4] != PROBE_CNFG00 for r in recs):
                    return "CNFG_00 not at its probe value after a poll"
                return None
            return post

        norm = seqt([dict(tb=300, dtls=1 + i % 3) for i in range(6000)] +
                    [dict(tb=300, dtls=3, lcd=1)] * 600)
        check("G-CHG-RESTART open: 6600 polls of normal charging (CHG_DTLS 1-3, screen off/on): "
              "no restart write", True, norm, [True] * 6600, post=restarts_at([], 0))

        def full_seq(rechg_dtls):
            return seqt([dict(tb=300, v=4320, dtls=2, cap=97)] * 3          # charging
                        + [dict(tb=300, v=4330, dtls=4, cap=100)] * 3       # 4.9's full: stop
                        + [dict(tb=300, v=4300, dtls=0xb, cap=100)] * 12    # watchdog expired
                        + [dict(tb=300, v=4270, dtls=rechg_dtls, cap=99)]   # VCELL <= 4280
                        + [dict(tb=300, v=4280, dtls=1, cap=99)] * 8)       # charging again
        fk = [True] * 3 + [False] * 15 + [True] * 9
        check("G-CHG-RESTART open: full stop, watchdog expired, recharge at 4270 mV: one restart "
              "at the recharge kick", True, full_seq(0xb), fk, post=restarts_at([18]))
        check("G-CHG-RESTART open: the same with the charger still done (CHG_DTLS 4) at the "
              "recharge: the 4.9 recharge alone restarts", True, full_seq(4), fk, post=restarts_at([18]))
        check("G-CHG-RESTART closed: the same: kick goes on, no restart write", False, full_seq(0xb),
              [True] * 27, post=restarts_at([], 0))
        check("G-CHG-RESTART open: full stop, recharge due (4200 mV, cold tier) while the cold tier "
              "refuses the kick (CC 1000 mA), unplug, replug charging: the unplug drops it, no restart",
              True,
              seqt([dict(tb=300, v=4330, dtls=4, cap=100, cc=1000)] * 3
                   + [dict(tb=140, v=4290, dtls=4, cap=99, cc=1000)] * 3
                   + [dict(tb=140, v=4190, dtls=4, cap=99, cc=1000)]
                   + [dict(tb=300, cable=NONE, inp=0, v=4190, dtls=8, cap=99, cc=1000)]
                   + [dict(tb=300, v=4190, dtls=1, cap=99, cc=1000)] * 6),
              [False] * 7 + [None] + [True] * 6, post=restarts_at([], 0))

        def stop_seq(stop, recover, n=12, stuck=1):
            # the restart runs the charger again (CHG_DTLS 1) unless @stuck > 1
            return seqt([dict(tb=300)] * 3 + [dict(stop, dtls=1)] * 8
                        + [dict(stop, dtls=0xb)] * (n - 8)                  # ~80 s: expired
                        + [dict(recover, dtls=0xb)] * stuck + [dict(recover, dtls=1)] * (9 - stuck))
        check("G-CHG-RESTART open: overheat, recovery, the charger stays 0x0B for 3 polls: restarted "
              "at every kick (4.9 does the same at every health poll), then charging", True,
              stop_seq(dict(tb=510), dict(tb=300), stuck=3), [True] * 3 + [False] * 12 + [True] * 9,
              post=restarts_at([15, 16, 17]))
        for nm, stop, rec in (("overheat 51.0 C", dict(tb=510), dict(tb=300)),
                              ("cold -1.0 C", dict(tb=-10), dict(tb=250)),
                              ("high swelling 42.0 C", dict(tb=420, v=4100), dict(tb=390, v=4100)),
                              ("USB connector 85.0 C", dict(tb=300, tu=850), dict(tb=300, tu=700))):
            check("G-CHG-RESTART open: %s for 2 min (watchdog expired), recovery: one restart at the "
                  "first kick" % nm, True, stop_seq(stop, rec), [True] * 3 + [False] * 12 + [True] * 9,
                  post=restarts_at([15]))
        check("G-CHG-RESTART open: CHG_DTLS 0x08 at a kick: restart (4.9's condition)", True,
              seqt([dict(tb=300)] * 3 + [dict(tb=300, dtls=8)] + [dict(tb=300)] * 3),
              [True] * 7, post=restarts_at([3]))
        check("G-CHG-RESTART open: safety timer stop (19 h), replug after the watchdog expired: "
              "one restart at the first kick", True,
              seqt([dict(tb=300)] * 6850 + [dict(tb=300, dtls=0xb)] * 3
                   + [dict(tb=300, cable=NONE, inp=0, dtls=8)]
                   + [dict(tb=300, dtls=0xb)] + [dict(tb=300, dtls=1)] * 3),
              None, post=restarts_at([6854]))

        # the CHG-on write fails: retried every poll, no kick while CHG is
        # cleared, the wakeup source held until CHG is set again (r4)
        def failed_on(n_fail):
            def post(recs):
                r = recs[3]
                if not (r[0] and r[1] == 0 and r[2] == 1 and r[4] == PROBE_CNFG00 & ~1 and r[5]):
                    return "the failed restart: %s" % (r,)
                for i in range(4, 4 + n_fail - 1):
                    if recs[i][0] or recs[i][2] != 1 or recs[i][4] != PROBE_CNFG00 & ~1 or not recs[i][5]:
                        return "retry %d: %s (want no kick, 1 failure, CHG cleared, awake)" % (i, recs[i])
                ok = recs[3 + n_fail]
                if not (ok[1] == 1 and ok[4] == PROBE_CNFG00 and ok[5]):
                    return "the successful retry: %s" % (ok,)
                if any(r[4] != PROBE_CNFG00 or r[3] for r in recs[4 + n_fail:]):
                    return "after the retry: %s" % (recs[4 + n_fail:],)
                return None
            return post
        for n_fail in (1, 3):
            # poll 3 restarts and its CHG-on fails; polls 4.. retry (n_fail - 1 more
            # failures); poll 3 + n_fail succeeds (the charger runs again: CHG_DTLS 1)
            seq = seqt([dict(tb=300)] * 3 + [dict(tb=300, dtls=0xb)] * n_fail
                       + [dict(tb=300, dtls=1)] * 5)
            check("G-CHG-RESTART open: CHG-on fails %d time(s): retried every poll, no kick and "
                  "awake while CHG is cleared, then charging" % n_fail, True, seq, None,
                  inj={3 + i: 1 for i in range(n_fail)}, post=failed_on(n_fail))

        # int14 r5 (Sol R4-S1): a CHG-on owed by a failed restart crosses into a
        # 4.9 stop: no CHG-on while 4.9 has charging off (the invariant in
        # run()); CHG stays cleared through the stop and is set again at the
        # first poll 4.9 charges again (after the replug for the stops that last
        # until unplug); the wakeup source is held through a stop that can end
        # with the input kept, released in the safety-timer and CISD stops.
        def crossed(hold):
            def post(recs):
                r = recs[3]
                if not (r[0] == 1 and r[2] == 1 and r[4] == PROBE_CNFG00 & ~1):
                    return "poll 3, the failed restart: %s" % (r,)
                k = next((i for i in range(4, len(recs)) if recs[i][0]), None)
                if k is None:
                    return "charging never resumed: %s" % (recs[4:],)
                # the owed CHG-on; at 4.9's recharge also the restart (off/on) after the kick
                if not (recs[k][1] >= 1 and recs[k][4] == PROBE_CNFG00 and recs[k][7] >= 1):
                    return "poll %d, the owed CHG-on with the first kick: %s" % (k, recs[k])
                for i in range(4, k):
                    if recs[i][1] or recs[i][4] != PROBE_CNFG00 & ~1:
                        return "poll %d before charging resumed: CHG set (%s)" % (i, recs[i])
                stop = [i for i in range(6, k) if recs[i][7] == 0 and not recs[i][0]]
                if hold is not None and any(recs[i][5] != hold for i in stop if recs[i][3] == 0):
                    return "wakeup source during the stop %s (want %d)" % (
                        [recs[i][5] for i in stop], hold)
                return None
            return post

        INJ = {3: 1, 4: 1, 5: 1}        # every CHG-on of polls 3-5 fails
        for nm, stop, rec, hold in (
                ("battery missing", dict(present=0), dict(), 1),
                ("overheat 51.0 C", dict(tb=510), dict(), 1),
                ("cold -1.0 C", dict(tb=-10), dict(tb=250), 1),
                ("high swelling 42.0 C", dict(tb=420, v=4100), dict(tb=390, v=4100), 1),
                ("USB connector 85.0 C", dict(tb=300, tu=850), dict(tb=300, tu=700), 1),
                ("input overvoltage", dict(vbus=2), dict(), 0),
                ("input undervoltage", dict(vbus=1, dtls=8), dict(), 0),
                ("4.9's full (then the recharge at 4270 mV)", dict(v=4330, dtls=4, cap=100),
                 dict(v=4270, cap=99), 0)):
            stop = dict(dict(tb=300), **stop)
            rec = dict(dict(tb=300), **rec)
            check("R4-S1: CHG-on owed (failed restart) into a %s stop: CHG stays cleared, set again "
                  "only when 4.9 charges again" % nm, True,
                  seqt([dict(tb=300)] * 3 + [dict(tb=300, dtls=0xb)] + [stop] * 8 + [rec] * 6),
                  None, inj=INJ, post=crossed(hold))
        check("R4-S1: CHG-on owed into the CISD stop (VCELL > 4400 mV twice, until unplug): CHG "
              "cleared through it, not held awake, set again after the replug", True,
              seqt([dict(tb=300)] * 3 + [dict(tb=300, dtls=0xb)] + [dict(tb=300, v=4420)] * 2
                   + [dict(tb=300, v=4300)] * 6 + [dict(tb=300, cable=NONE, inp=0)]
                   + [dict(tb=300, v=4300)] * 4),
              None, inj=INJ, post=crossed(0))
        check("R4-S1: CHG-on owed into the safety-timer stop (19 h, until unplug): CHG cleared "
              "through it, not held awake, set again after the replug", True,
              seqt([dict(tb=300)] * 6830 + [dict(tb=300, dtls=0xb)] + [dict(tb=300)] * 30
                   + [dict(tb=300, cable=NONE, inp=0)] + [dict(tb=300)] * 4),
              None, inj={6830 + i: 1 for i in range(16)},
              post=lambda recs: crossed(0)(recs[6827:]))

        # int14 r5 (Sol R4-S2): the hold over failed samples and the unplug
        def unplug_then_failures(recs):
            if not (recs[3][2] == 1 and recs[4][2] == 1 and recs[4][5] == 1):
                return "polls 3-4, the owed CHG-on failing while plugged (held): %s" % (recs[3:5],)
            if recs[5][5] or recs[5][7]:
                return "poll 5, the confirmed unplug: held %d, CHG-on %d" % (recs[5][5], recs[5][7])
            if any(r[5] or r[7] or r[0] for r in recs[6:11]):
                return "polls 6-10, failed samples after the unplug: %s (want no hold, no write)" % (
                    recs[6:11],)
            if not (recs[11][0] and recs[11][1] == 1 and recs[11][7] == 1 and recs[11][4] == PROBE_CNFG00):
                return "poll 11, the attach: %s (want CHG set again, then the kick)" % (recs[11],)
            return None
        check("R4-S2: CHG-on owed, confirmed unplug, then failed samples: no hold on battery, no "
              "write; the attach sets CHG again", True,
              seqt([dict(tb=300)] * 3 + [dict(tb=300, dtls=0xb)] + [dict(tb=300)]
                   + [dict(tb=300, cable=NONE, inp=0)] * 6 + [dict(tb=300)] * 4),
              None, inj={3: 1, 4: 1, **{6 + i: SAMPLE_FAIL for i in range(5)}},
              post=unplug_then_failures)

        def plugged_failures(recs):
            if any(not r[5] or r[7] or r[0] for r in recs[4:10]):
                return "polls 4-9, failed samples while plugged: %s (want held, no write)" % (recs[4:10],)
            if not (recs[10][0] and recs[10][1] == 1 and recs[10][4] == PROBE_CNFG00):
                return "poll 10, the first valid sample: %s (want CHG set again, kick)" % (recs[10],)
            return None
        check("R4-S2: CHG-on owed, then failed samples while the last confirmed input is plugged: "
              "held, no write; the next valid sample sets CHG again", True,
              seqt([dict(tb=300)] * 3 + [dict(tb=300, dtls=0xb)] + [dict(tb=300)] * 10),
              None, inj={3: 1, **{4 + i: SAMPLE_FAIL for i in range(6)}}, post=plugged_failures)

        def dead(recs):
            if any(r[5] or r[7] or r[0] or r[4] != PROBE_CNFG00 & ~1 for r in recs[4:]):
                return "after the permanent kick fault: %s (want no hold, no write, CHG cleared)" % (
                    recs[4:],)
            return None
        check("R4-S2: CHG-on owed, then a permanent kick fault (CNFG_06 changed): released, never "
              "written again", True,
              seqt([dict(tb=300)] * 3 + [dict(tb=300, dtls=0xb)] + [dict(tb=300)] * 6),
              None, inj={3: 1, 4: KICK_DEAD}, post=dead)

        # int14 r5: unbind/shutdown with a CHG-on owed
        def unbind_post(want_cnfg, want_on):
            def post(recs):
                r = recs[-1]
                if r[4] != want_cnfg or r[7] != want_on:
                    return "at the unbind: CNFG_00 %02x, CHG-on writes %d (want %02x, %d)" % (
                        r[4], r[7], want_cnfg, want_on)
                return None
            return post
        check("r5 unbind: CHG-on owed, the last poll allowed charging (its CHG-on failed): set at the "
              "unbind", True, seqt([dict(tb=300)] * 3 + [dict(tb=300, dtls=0xb)] + [dict(tb=300)]),
              None, inj={3: 1, 4: 1 + UNBIND}, post=unbind_post(PROBE_CNFG00, 2))
        check("r5 unbind: CHG-on owed during an overheat stop: left cleared (as 4.9)", True,
              seqt([dict(tb=300)] * 3 + [dict(tb=300, dtls=0xb)] + [dict(tb=510)] * 4),
              None, inj={3: 1, 4: 1, 5: 1, 7: UNBIND}, post=unbind_post(PROBE_CNFG00 & ~1, 0))
        check("chg-49 r6 unbind: CHG left cleared over an unplug, no input at all: left cleared (as 4.9)", True,
              seqt([dict(tb=300)] * 3 + [dict(tb=300, dtls=0xb)] + [dict(tb=300, cable=NONE, inp=0, vbus=0)] * 2),
              None, inj={3: 1, 5: UNBIND}, post=unbind_post(PROBE_CNFG00 & ~1, 0))
        check("chg-49 r5 unbind: CHG left cleared, no cable but a sagging source (CHGIN_DTLS 01): left cleared",
              True, seqt([dict(tb=300)] * 3 + [dict(tb=300, dtls=0xb)] + [dict(tb=300, cable=NONE, inp=0, vbus=1)] * 2),
              None, inj={3: 1, 5: UNBIND}, post=unbind_post(PROBE_CNFG00 & ~1, 0))
        check("r5 unbind: unplugged, a permanent kick fault: left cleared", True,
              seqt([dict(tb=300)] * 3 + [dict(tb=300, dtls=0xb)] + [dict(tb=300, cable=NONE, inp=0, vbus=0)] * 2),
              None, inj={3: 1, 4: KICK_DEAD, 5: UNBIND}, post=unbind_post(PROBE_CNFG00 & ~1, 0))
        check("chg-49 r6 unbind: the last poll allowed charging (its CHG-on failed), a permanent kick fault "
              "before the unbind: left cleared", True,
              seqt([dict(tb=300)] * 3 + [dict(tb=300, dtls=0xb)] + [dict(tb=300)]),
              None, inj={3: 1, 4: 1 + UNBIND + KICK_LATE}, post=unbind_post(PROBE_CNFG00 & ~1, 1))

        # random walks
        rnd = random.Random(a.seed)
        rinj = random.Random(a.seed + 5)
        seqs = []
        for k in range(a.seqs + a.long):
            longrun = k >= a.seqs
            n = 7500 if longrun else a.polls
            gate = rnd.random() < 0.5
            tb = rnd.randint(-100, 600) if not longrun else rnd.randint(150, 380)
            tu = tb + rnd.randint(-50, 100)
            tc_off = rnd.randint(-50, 200)
            v = rnd.randint(3600, 4300)
            cable = rnd.choice([USB, USB, USB, WL] + ([] if longrun else [NONE]))
            cc = rnd.choice([450, 900, 950, 1000, 1400, 1450, 1500])
            inp = rnd.choice([425, 430, 450, 500, 600, 650])
            cv = rnd.choice([4350, 4350, 4150])
            lcd = 0
            vbus = 3
            present = 1
            iavg = 300
            cap = rnd.randint(10, 100)
            dtls = 1
            t = rnd.randint(1, 1000)
            seq = []
            for _ in range(n):
                t += 10
                jump = 0.0002 if longrun else 0.02
                if rnd.random() < jump:
                    tb = rnd.randint(-100, 600)
                else:
                    tb += rnd.choice([-10, -5, -1, 0, 0, 0, 0, 1, 5, 10] if not longrun else
                                     [-1, 0, 0, 0, 0, 0, 0, 0, 1])
                tb = max(-200, min(900, tb)) if not longrun else max(120, min(400, tb))
                if rnd.random() < (0.0002 if longrun else 0.02):
                    tu = rnd.randint(-100, 950)
                elif longrun:
                    tu = tb + rnd.choice([0, 20, 50])
                else:
                    tu += rnd.choice([-20, -5, 0, 0, 5, 20])
                tu = max(-200, min(1000, tu))
                if rnd.random() < 0.05:
                    tc_off = rnd.randint(-50, 200)
                if rnd.random() < (0.00002 if longrun else 0.03):
                    cable = NONE if cable != NONE else rnd.choice([USB, USB, WL])
                v += rnd.choice([-20, -5, 0, 0, 5, 10, 20])
                v = max(3500, min(4400 if longrun else 4410, v))
                av = v + rnd.randint(-15, 15)
                if rnd.random() < (0.002 if longrun else 0.05):
                    dtls = rnd.choice([0, 1, 2, 3, 4, 4, 8, 0xb])
                if rnd.random() < (0.0003 if longrun else 0.01):
                    lcd = rnd.choice([-1, 0, 1]) if not longrun else rnd.choice([0, 0, 0, 1])
                if not longrun and rnd.random() < 0.01:
                    vbus = rnd.choice([3, 3, 3, 0, 1, 2])
                if not longrun and rnd.random() < (0.001 if present else 0.05):
                    present = 1 - present
                if rnd.random() < (0.0003 if longrun else 0.02):
                    iavg = rnd.choice([-200, -50, 100, 300])
                if rnd.random() < 0.01:
                    cap = rnd.randint(10, 100)
                if longrun:
                    # quiet: the safety timer must be able to run out
                    iavg = -100 if rnd.random() < 0.001 else 300
                    if k % 2:
                        cap = min(cap, 99)
                seq.append((t, tb, tb + tc_off, tu, cable, v, av, inp if cable != NONE else 0,
                            cc, cv, dtls, iavg, cap, lcd, vbus, present))
            # r5 (Sol R4-S1): failing CHG-on writes in ~30 % of the gate-open
            # walks (own RNG: the walks stay the same); the invariant in run()
            # (no CHG-on while 4.9 has charging off) is checked on every poll
            if gate and rinj.random() < 0.3:
                seqs.append((gate, seq, {i: 1 for i in range(len(seq)) if rinj.random() < 0.05}))
            else:
                seqs.append((gate, seq))
        bad, out, recs = run(exe, seqs)
        ninj = sum(1 for s in seqs if len(s) > 2)
        nowed = sum(1 for r in recs if r[2])
        print("  random: %d walks with failing CHG-on writes, %d failed CHG-on attempts (every poll "
              "checked: no CHG-on while 4.9 has charging off)" % (ninj, nowed))
        if not ninj or not nowed:
            fails += 1
            print("FAIL random walks never failed a CHG-on")
        polls = sum(len(s[1]) for s in seqs)
        nrestart = sum(r[1] for r in recs)
        print("  random: %d G-CHG-RESTART restarts (gate open, each one checked against its cause)" % nrestart)
        if nrestart == 0:
            fails += 1
            print("FAIL random walks never restarted with the gate open")
        reasons = {}
        for o in out:
            if o.startswith("0"):
                k = o.split(" ", 2)[2]
                reasons[k] = reasons.get(k, 0) + 1
        for k, n in sorted(reasons.items(), key=lambda x: -x[1]):
            print("  stop reason %8d  %s" % (n, k))
        print("%s random: %d sequences (%d long), %d polls, %d driver stops, %d mismatches" %
              ("PASS" if not bad else "FAIL", len(seqs), a.long, polls, sum(reasons.values()), len(bad)))
        for p, why in bad[:10]:
            print("  mismatch at %s: %s" % (p, why))
        fails += bool(bad)
        print("kick49-test: %s" % ("PASS" if not fails else "FAIL (%d)" % fails))
        return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
