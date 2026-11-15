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
         "t49_set_status", "t49_input_health", "t49_safety_step", "t49_recharge_due",
         "mx_kick_t49", "mx_kick_t49_limit")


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
        if re.match(r"#define\s+(T49_\w+|DTLS01_CHG|DTLS00_\w+|IN_DTLS_\w+|CNFG00_\w+)\b", l):
            defs.append(l)
    body = "".join(cut_func(text, n) for n in FUNCS)
    c = r"""
#include <stdio.h>
#include <stdbool.h>
#include <stdint.h>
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
	bool t49_cisd_ov;
	u64 t49_expired_ms, t49_prev_s, t49_poll_s;
	bool restart_en;
};
struct mx_snap {
	u64 t_ms; int cable, vcell_mv, avgvcell_mv, input_ma, iavg_ma, capacity, vmax_uv;
	u8 cnfg00, cnfg02, cnfg04, dtls0, dtls1;
	bool present;
};
""" + "\n".join(defs) + "\n" + body + r"""
int main(void)
{
	struct mx_ro m = { 0 };
	struct mx_snap s;
	long long t;
	int tb, tc, tu, cable, v, av, in, cc, cv, dtls, iavg, cap, lcd, vbus, present, gate;

	while (scanf("%lld %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d", &t, &tb, &tc, &tu, &cable,
		     &v, &av, &in, &cc, &cv, &dtls, &iavg, &cap, &lcd, &vbus, &present, &gate) == 17) {
		const char *w, *l;
		int r;

		if (cable == 0) {	/* new sequence: driver probe state */
			m = (struct mx_ro){ 0 };
			m.t49_expired_ms = T49_EXPIRED_MS;
			m.t49_disp = -1;
			m.restart_en = gate;
			continue;
		}
		s.t_ms = (u64)t * 1000; s.cable = cable; s.vcell_mv = v; s.avgvcell_mv = av;
		s.input_ma = in; s.iavg_ma = iavg; s.capacity = cap; s.vmax_uv = 5000000;
		s.cnfg02 = (u8)(cc / 50); s.dtls1 = (u8)dtls; s.cnfg04 = 0;
		s.cnfg00 = 0x15; s.dtls0 = (u8)((vbus << 5) | (vbus << 3)); s.present = present;
		for (r = 0; r < 256; r++)
			if (conv_float_mv((u8)r) == cv) { s.cnfg04 = (u8)r; break; }
		m.t49_disp = (s8)lcd;
		w = mx_kick_t49(&m, &s, tb, tc, tu);
		l = mx_kick_t49_limit(&m, &s);
		printf("%d %llu %s\n", !w && !l, (unsigned long long)m.t49_expired_ms,
		       w ? w : l ? l : "-");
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
    def __init__(self, gate):
        self.gate = gate               # G-CHG-RESTART (driver side difference only)
        self.cable = NONE
        self.status = "DISCHARGING"
        self.health = "GOOD"
        self.mode = "1ST"              # charging_mode
        self.swelling = 0
        self.block = False
        self.ev = 0
        self.mix = False
        self.chg_limit = False
        self.is_recharging = False
        self.expired_time = EXPIRED
        self.prev_safety_time = 0
        self.discharging_cnt = 0
        self.stop_timer = False
        self.polling_count = 1         # 1: full poll
        self.ab_vbat_check_count = 0   # sec_cisd.c
        self.cisd_over_voltage = False

    def set_ev(self, val, mask):
        self.ev = (self.ev & ~mask) | val

    def set_charging_status(self, st):
        """sec_bat_set_charging_status() (sec_battery.c:1140)"""
        if st in ("NOT_CHARGING", "DISCHARGING"):
            self.expired_time = EXPIRED
            self.prev_safety_time = 0
        self.status = st

    def set_charge(self, mode):        # sec_bat_set_charge(): CHARGING clears charging_block
        self.block = mode != "CHARGING"

    def poll(self, t, tb, tc, tu, cable, v, av, inp, cc, cv, dtls, iavg, cap, lcd, vbus=3, present=1):
        lcd = lcd != 0                 # lcd_status; unknown (-1): on
        if cable != self.cable:
            if cable == NONE:          # detach: DISCHARGING
                self.set_charging_status("DISCHARGING")
                self.health = "GOOD"
                self.cisd_over_voltage = False
                self.mix = self.chg_limit = False
                self.swelling = 0
                self.is_recharging = False
                self.expired_time = EXPIRED
                self.prev_safety_time = 0
            elif self.cable == NONE:   # attach
                self.set_charging_status("CHARGING")
                self.mode = "1ST"
                self.set_charge("CHARGING")
                self.polling_count = 1
            self.cable = cable
        if cable == NONE:
            self.swelling = 0          # swelling check while DISCHARGING
            self.set_ev(0, SW_MODE)
            self.mode = "1ST"
            return None
        wl = cable == WL
        full_poll = self.polling_count == 1
        self.polling_count = 1 if self.polling_count >= 3 else self.polling_count + 1
        # sec_bat_cisd_check() (sec_cisd.c:40)
        if self.status in ("CHARGING", "FULL"):
            self.ab_vbat_check_count = self.ab_vbat_check_count + 1 if v > 4400 else 0
            if self.ab_vbat_check_count >= 2 and not self.cisd_over_voltage:
                # POWER_SUPPLY_EXT_PROP_VBAT_OVP (sec_battery.c:4360)
                self.is_recharging = False
                self.mode = "NONE"
                self.health = "VBAT_OVP"
                self.set_charging_status("NOT_CHARGING")
                self.set_charge("CHARGING_OFF")
                self.cisd_over_voltage = True
        elif self.status == "NOT_CHARGING":
            self.ab_vbat_check_count = self.ab_vbat_check_count + 1 if v > 4400 else 0
        # 1. sec_bat_battery_cable_check()
        if not present:
            self.health = "UNSPEC_FAILURE"
            if self.status != "DISCHARGING":
                self.set_charging_status("NOT_CHARGING")
                self.set_charge("BUCK_OFF")
            self.continue_monitor(t, tb, tc, wl, inp, cc, iavg, lcd)
            return self.result(wl, cc, cv, inp)
        if self.health == "UNSPEC_FAILURE":
            self.health = "GOOD"
            if self.status == "NOT_CHARGING":
                self.set_charging_status("CHARGING")
                if not self.swelling:
                    self.set_charge("CHARGING")
        # 2. sec_bat_voltage_check(): sec_bat_ovp_uvlo()
        if not (self.status == "FULL" and self.mode == "NONE") and \
                self.health in ("GOOD", "OVERVOLTAGE", "UNDERVOLTAGE"):
            if vbus == 2:
                h = "OVERVOLTAGE"
            elif not wl and vbus <= 1 and ((dtls & 8) or self.health == "UNDERVOLTAGE"):
                h = "UNDERVOLTAGE"     # CNFG_00 buck and charger on in this model
            else:
                h = "GOOD"
            if h != self.health:       # sec_bat_ovp_uvlo_result()
                self.health = h
                if h == "GOOD":
                    self.set_charging_status("CHARGING")
                    self.mode = "1ST"
                    if not self.swelling:
                        self.set_charge("CHARGING")
                else:
                    self.set_charging_status("NOT_CHARGING")
                    self.set_charge("CHARGING_OFF")
                    self.mode = "NONE"
                    self.is_recharging = False
                self.continue_monitor(t, tb, tc, wl, inp, cc, iavg, lcd)
                return self.result(wl, cc, cv, inp)
        if self.check_recharge(v, dtls):           # sec_bat_voltage_check() -> false
            self.mode = "1ST"
            self.is_recharging = True
            if not self.swelling:
                self.set_charge("CHARGING")
            self.continue_monitor(t, tb, tc, wl, inp, cc, iavg, lcd)
            return self.result(wl, cc, cv, inp)
        if not full_poll:                          # skip_current_monitor
            return self.result(wl, cc, cv, inp)
        if not self.time_management():
            self.continue_monitor(t, tb, tc, wl, inp, cc, iavg, lcd)
            return self.result(wl, cc, cv, inp)
        if not self.temperature_check(tb, tu, wl, cap):
            self.continue_monitor(t, tb, tc, wl, inp, cc, iavg, lcd)
            return self.result(wl, cc, cv, inp)
        self.swelling_check(tb, v)
        if self.swelling and not self.block:   # sec_bat_swelling_fullcharged_check()
            # sec_bat_swelling_fullcharged_check(): charger status FULL (0x3/0x4)
            if dtls in (3, 4):
                self.mode = "NONE"
                self.is_recharging = False
                self.swelling = 2
                self.set_charge("CHARGING_OFF")
                self.expired_time = EXPIRED
                self.prev_safety_time = 0
        elif (self.mode != "NONE" and self.status != "NOT_CHARGING" and dtls == 4
              and v >= 4250 and cap >= 100):
            # sec_bat_fullcharged_check(): the 2nd full (mapped to the charger's done)
            self.set_charging_status("FULL")
            self.mode = "NONE"
            self.is_recharging = False
            self.set_charge("CHARGING_OFF")
        self.continue_monitor(t, tb, tc, wl, inp, cc, iavg, lcd)
        return self.result(wl, cc, cv, inp)

    def check_recharge(self, v, dtls):
        if self.swelling:
            return False
        if self.status == "CHARGING" and self.mode == "NONE":
            return True                            # NOTIMEFULL
        if self.status == "FULL" and self.mode == "NONE":
            rv = FLOAT - 150 if self.ev & LOW_TEMP else 4280
            due = v <= rv if self.gate else dtls <= 2
            if due:
                self.expired_time = RECHG_EXPIRED
                self.prev_safety_time = 0
                return True
        return False

    def time_management(self):
        if self.block:                             # charging_start_time == 0
            return True
        if self.status in ("CHARGING", "FULL") and self.expired_time == 0:
            self.mode = "NONE"
            self.health = "SAFETY_TIMER_EXPIRE"
            self.set_charging_status("NOT_CHARGING")
            self.is_recharging = False
            self.set_charge("CHARGING_OFF")
            return False
        return True

    def temperature_check(self, t, tu, wl, cap):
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
            if self.health != pre:
                self.set_charging_status("NOT_CHARGING")
                self.set_charge("BUCK_OFF")
                return False
            self.set_charge("CHARGING_OFF")
            return True                            # swelling check with NOT_CHARGING
        if self.status == "NOT_CHARGING":          # recovered
            self.set_charging_status("FULL" if cap >= 100 else "CHARGING")
            if t > 390 or t < 100:
                self.swelling = 1
                self.set_charge("BUCK_OFF")
                if t > 390:
                    self.set_ev(HIGH_SW, HIGH_SW)
                elif t < 100:
                    self.set_ev(LOW_SW, LOW_SW)
            else:
                if self.status == "FULL" and self.mode == "NONE":
                    self.set_charge("CHARGING_OFF")
                else:
                    self.set_charge("CHARGING")
                if t <= 150 or (t < 200 and pre == "COLD"):
                    self.set_ev(LOW_TEMP, SW_MODE)
            return False
        return True

    def swelling_check(self, t, v):
        if self.status in ("DISCHARGING", "NOT_CHARGING"):
            self.swelling = 0
            self.set_ev(0, SW_MODE)
            return
        en_swelling = en_rechg = False
        if not self.swelling:
            if t >= 410 or t <= 50:
                self.swelling = 1
                self.set_charge("BUCK_OFF")
                if t >= 410:
                    self.set_ev(HIGH_SW, SW_MODE)
                elif t <= 50:
                    self.set_ev(LOW_SW, SW_MODE)
                en_swelling = True
            elif t <= 150 and not (self.ev & LOW_TEMP):
                self.set_ev(LOW_TEMP, LOW_TEMP)
            elif t >= 200 and (self.ev & LOW_TEMP):
                self.set_ev(0, LOW_TEMP)
        if self.swelling:
            if 100 <= t <= 390:
                self.swelling = 0
                self.mode = "1ST"
                if t <= 150 or (t < 200 and (self.ev & LOW_SW)):
                    self.set_ev(LOW_TEMP, SW_MODE)
                else:
                    self.set_ev(0, SW_MODE)
                self.set_charge("CHARGING")
            elif v < 4000 and self.block:
                self.mode = "1ST"
                en_rechg = True
                self.set_charge("CHARGING")
                if t < 100:
                    self.set_ev(LOW_SW, SW_MODE)
                elif t > 390:
                    self.set_ev(HIGH_SW, SW_MODE)
        if en_swelling and not en_rechg:
            self.expired_time = EXPIRED
            self.prev_safety_time = 0

    def continue_monitor(self, t, tb, tc, wl, inp, cc, iavg, lcd):
        if not wl:
            self.mix = (not self.mix and tb >= 420 and tc >= 500) or (self.mix and tb > 390)
            self.chg_limit = False
        else:
            self.mix = False
            self.chg_limit = (not self.chg_limit and tb >= 380) or (self.chg_limit and tb > 360)
        if not self.block:
            self.calculate_safety_time(t, inp, cc, iavg, lcd)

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
              (not self.block or (self.mode == "NONE" and not self.swelling and not self.gate)))
        if self.swelling and not self.block and cv > 4150:
            on = False                             # R3-S2: no swelling top-up without CV 4150
        if on:
            cap = None
            if self.ev & LOW_SW:
                cap = 950
            elif self.ev & HIGH_SW:
                cap = 950 if wl else 1400
            elif self.ev & LOW_TEMP:
                cap = 950
            if cap is not None and cc > cap:
                on = False
            if self.mix and inp > 425:
                on = False
            if self.chg_limit and inp > 600:
                on = False
        return on, self.expired_time


def run(exe, seqs):
    lines, want = [], []
    for gate, seq in seqs:
        lines.append(" ".join(["0"] * 16 + [str(int(gate))]))
        b = Sec49(gate)
        for p in seq:
            r = b.poll(*p)
            lines.append(" ".join(str(int(x)) for x in p) + " %d" % gate)
            want.append((p, r))
    out = subprocess.run([exe], input="\n".join(lines) + "\n", capture_output=True,
                         text=True, check=True).stdout.splitlines()
    assert len(out) == len(want), (len(out), len(want))
    bad = []
    for (p, r), o in zip(want, out):
        got, exp_ms, why = o.split(" ", 2)
        if r is None:
            if got != "1":
                bad.append((p, "no input: driver stops (%s)" % why))
            continue
        on, model_ms = r
        if bool(int(got)) != on or int(exp_ms) != model_ms:
            bad.append((p, "4.9 %s (timer %d ms), driver %s (timer %s ms; %s)" %
                        ("kick" if on else "no kick", model_ms,
                         "kicks" if got == "1" else "stops", exp_ms, why)))
    return bad, out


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

        def check(name, gate, seq, exp_kicks):
            nonlocal fails
            b = Sec49(gate)
            model = [b.poll(*p) for p in seq]
            model = [None if r is None else r[0] for r in model]
            bad, out = run(exe, [(gate, seq)])
            drv = [o.split(" ", 2)[2] for o in out]
            ok = (exp_kicks is None or model == exp_kicks) and not bad
            print("%s %s" % ("PASS" if ok else "FAIL", name))
            if not ok:
                fails += 1
                print("  expected %s\n  4.9 model %s\n  driver %s\n  %s" %
                      (exp_kicks, model, drv, bad[:3]))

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

        # random walks
        rnd = random.Random(a.seed)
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
            seqs.append((gate, seq))
        bad, out = run(exe, seqs)
        polls = sum(len(s) for _, s in seqs)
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
