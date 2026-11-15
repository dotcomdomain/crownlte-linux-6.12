#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
int13-fix r2: the charger watchdog kick's temperature policy against 4.9.

Compiles the driver's own mx_kick_t49() / mx_kick_t49_limit() (with the
T49_* constants, cut out of drivers/power/supply/max77705-ro-battery.c) on
the host and runs them poll by poll against a model of 4.9's
sec_battery.c (sec_bat_cable_work() detach/attach, sec_bat_check_mix_temp(),
sec_bat_check_wpc_temp(), sec_bat_temperature_check(),
sec_bat_swelling_check(), sec_bat_swelling_fullcharged_check(),
sec_bat_set_charging_current()) with the crownlte 4.9 DT values. Every poll
with an input must agree on "4.9 has charging on and the charger setting
is within 4.9's limits" (= the kick may go on). Fixed scenarios (the
i13fix trial: 44.8 C charger NTC at 450 mA) plus random walks.

Usage: kick49-test.py [--src TREE] [--seqs N] [--polls N] [--seed S]
"""
import argparse
import os
import random
import re
import subprocess
import sys
import tempfile

DRV = "drivers/power/supply/max77705-ro-battery.c"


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
    defs = "".join(l + "\n" for l in text.splitlines()
                   if re.match(r"#define\s+T49_\w+", l))
    body = "".join(cut_func(text, n) for n in
                   ("conv_chg_cc_ma", "t49_event", "t49_off", "mx_kick_t49", "mx_kick_t49_limit"))
    c = r"""
#include <stdio.h>
#include <stdbool.h>
typedef unsigned char u8;
#define max(a, b) ((a) > (b) ? (a) : (b))
enum mx_cable { CABLE_NONE = 1, CABLE_USB = 4, CABLE_WIRELESS = 10 };
struct mx_ro {
	u8 t49_health, t49_ev;
	bool t49_online, t49_notchg, t49_swell, t49_block, t49_mix, t49_wpc_limit;
};
struct mx_snap { int cable, vcell_mv, avgvcell_mv, input_ma; u8 cnfg02; };
""" + defs + body + r"""
int main(void)
{
	struct mx_ro m = { 0 };
	struct mx_snap s;
	int tb, tc, cable, v, av, in, cc;

	while (scanf("%d %d %d %d %d %d %d", &tb, &tc, &cable, &v, &av, &in, &cc) == 7) {
		const char *w, *l;

		if (cable == 0) {	/* new sequence: driver probe state */
			m = (struct mx_ro){ 0 };
			continue;
		}
		s.cable = cable; s.vcell_mv = v; s.avgvcell_mv = av; s.input_ma = in;
		s.cnfg02 = (u8)(cc / 50);
		w = mx_kick_t49(&m, &s, tb, tc);
		l = mx_kick_t49_limit(&m, &s);
		printf("%d %s\n", !w && !l, w ? w : l ? l : "-");
	}
	return 0;
}
"""
    cf = os.path.join(tmp, "k49.c")
    open(cf, "w").write(c)
    exe = os.path.join(tmp, "k49")
    r = subprocess.run(["cc", "-O1", "-Wall", "-Werror", "-o", exe, cf],
                       capture_output=True, text=True)
    if r.returncode:
        sys.exit("kick49-test: build failed\n" + r.stderr)
    return exe


# ---- 4.9 model (sec_battery.c, crownlte eur_open DT), 0.1 C
NONE, USB, WL = 1, 4, 10
LOW_SW, HIGH_SW, LOW_TEMP = 0x10, 0x20, 0x80
SW_MODE = LOW_SW | HIGH_SW | LOW_TEMP


class Sec49:
    def __init__(self):
        self.cable = NONE
        self.status = "DISCHARGING"
        self.health = "GOOD"
        self.swelling = 0          # 0 NONE, 1 CHARGING, 2 FULL
        self.block = False         # charging_block
        self.ev = 0
        self.mix = False
        self.chg_limit = False

    def set_ev(self, val, mask):
        self.ev = (self.ev & ~mask) | val

    def poll(self, tb, tc, cable, v, av, inp, cc):
        """True: 4.9 charges and the charger setting is within its limits"""
        if cable != self.cable:
            if cable == NONE:      # detach
                self.status = "DISCHARGING"
                self.health = "GOOD"
                self.mix = self.chg_limit = False
                self.swelling = 0
            elif self.cable == NONE:   # attach
                self.status = "CHARGING"
                self.block = False
            self.cable = cable
        if cable == NONE:          # swelling check while DISCHARGING
            self.swelling = 0
            self.set_ev(0, SW_MODE)
            return None
        wl = cable == WL
        # input current: mix (wired), wpc chg_limit (wireless, source battery NTC)
        if not wl:
            self.mix = (not self.mix and tb >= 420 and tc >= 500) or (self.mix and tb > 390)
            self.chg_limit = False
        else:
            self.mix = False
            self.chg_limit = (not self.chg_limit and tb >= 380) or (self.chg_limit and tb > 360)
        r = self.temperature_check(tb, wl)
        if r:
            self.swelling_check(tb, v)
            if self.swelling and not self.block:
                if max(v, av) >= 4150:     # charger FULL at CV 4150 mV, full_check_count 1
                    self.swelling = 2
                    self.block = True
        on = self.health == "GOOD" and self.status != "NOT_CHARGING" and not self.block
        if not on:
            return False
        if self.ev & LOW_SW:
            cap = 950
        elif self.ev & HIGH_SW:
            cap = 950 if wl else 1400
        elif self.ev & LOW_TEMP:
            cap = 950
        else:
            cap = None
        if cap is not None and cc > cap:
            return False
        if self.mix and inp > 425:     # 435 mA -> CNFG_09 0x10 = 425 mA
            return False
        if self.chg_limit and inp > 600:
            return False
        return True

    def temperature_check(self, t, wl):
        hi, hrec, lo, lrec = (450, 400, 0, 50) if wl else (500, 450, 0, 50)
        pre = self.health
        if t >= 800:
            if self.health != "OVERHEATLIMIT":
                self.health = "OVERHEATLIMIT"
        elif t >= hi:
            if self.health == "OVERHEATLIMIT":
                if t <= 750:
                    self.health = "OVERHEAT"   # recovery count -> > high_recovery: OVERHEAT
            elif self.health != "OVERHEAT":
                self.health = "OVERHEAT"
        elif lrec <= t <= hrec:
            if self.health in ("OVERHEAT", "OVERHEATLIMIT", "COLD"):
                self.health = "GOOD"
        elif t <= lo:
            if self.health != "COLD":
                self.health = "COLD"
        if self.health != "GOOD":
            if self.health != pre:
                self.status = "NOT_CHARGING"
                self.block = True          # BUCK_OFF / CHARGING_OFF
                return False
            self.block = True              # stays off (CHARGING_OFF below 4150 mV)
            return True
        if self.status == "NOT_CHARGING":  # recovered
            self.status = "CHARGING"
            if t > 390 or t < 100:
                self.swelling = 1
                self.block = True
                if t > 390:
                    self.set_ev(HIGH_SW, HIGH_SW)
                elif t < 100:
                    self.set_ev(LOW_SW, LOW_SW)
            else:
                self.block = False
                if t <= 150 or (t < 200 and pre == "COLD"):
                    self.set_ev(LOW_TEMP, SW_MODE)
            return False
        return True

    def swelling_check(self, t, v):
        if self.status in ("DISCHARGING", "NOT_CHARGING"):
            self.swelling = 0
            self.set_ev(0, SW_MODE)
            return
        if not self.swelling:
            if t >= 410 or t <= 50:
                self.swelling = 1
                self.block = True
                if t >= 410:
                    self.set_ev(HIGH_SW, SW_MODE)
                elif t <= 50:
                    self.set_ev(LOW_SW, SW_MODE)
            elif t <= 150 and not (self.ev & LOW_TEMP):
                self.set_ev(LOW_TEMP, LOW_TEMP)
            elif t >= 200 and (self.ev & LOW_TEMP):
                self.set_ev(0, LOW_TEMP)
        if self.swelling:
            if t <= 390 and t >= 100:
                self.swelling = 0
                if t <= 150 or (t < 200 and (self.ev & LOW_SW)):
                    self.set_ev(LOW_TEMP, SW_MODE)
                else:
                    self.set_ev(0, SW_MODE)
                self.block = False
            elif v < 4000 and self.block:
                self.block = False
                if t < 100:
                    self.set_ev(LOW_SW, SW_MODE)
                elif t > 390:
                    self.set_ev(HIGH_SW, SW_MODE)


def run(exe, seqs):
    lines = []
    want = []
    for seq in seqs:
        lines.append("0 0 0 0 0 0 0")
        b = Sec49()
        for p in seq:
            r = b.poll(*p)
            lines.append(" ".join(str(x) for x in p))
            want.append((p, r))
    out = subprocess.run([exe], input="\n".join(lines) + "\n", capture_output=True,
                         text=True, check=True).stdout.splitlines()
    assert len(out) == len(want), (len(out), len(want))
    bad = []
    for (p, r), o in zip(want, out):
        got, why = o.split(" ", 1)
        if r is None:
            if got != "1":
                bad.append((p, "no input: driver stops (%s)" % why))
            continue
        if bool(int(got)) != r:
            bad.append((p, "4.9 %s, driver %s (%s)" % ("charges" if r else "off/limited",
                                                       "kicks" if got == "1" else "stops", why)))
    return bad, out


def scenario(tbs, tc=None, cable=USB, v=3940, av=3940, inp=450, cc=450):
    return [(t, tc if tc is not None else t, cable, v, av, inp, cc) for t in tbs]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", default=".")
    ap.add_argument("--seqs", type=int, default=4000)
    ap.add_argument("--polls", type=int, default=300)
    ap.add_argument("--seed", type=int, default=49)
    a = ap.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        exe = build(a.src, tmp)
        fails = 0
        # fixed scenarios
        fixed = {
            "i13fix trial: batt 35.0 C, charger NTC 44.8 C, USB 450 mA": (
                [(350, 448, USB, 3939, 3941, 450, 450)] * 20, [True] * 20),
            "charger NTC alone up to 70.0 C (no 4.9 rule on 5 V)": (
                [(350, t, USB, 3939, 3941, 450, 450) for t in range(400, 701, 10)], [True] * 31),
            "battery 40.9 C charges, 41.0 C swelling off (VCELL 4100), 39.0 C on again": (
                scenario([409, 410, 400, 395, 391, 390], v=4100, av=4100),
                [True, False, False, False, False, True]),
            "swelling recharge below 4000 mV, ends at 4150 mV": (
                [(420, 420, USB, 3990, 3990, 450, 450), (420, 420, USB, 4100, 4090, 450, 450),
                 (420, 420, USB, 4150, 4140, 450, 450), (420, 420, USB, 4100, 4100, 450, 450)],
                [True, True, False, False]),
            "overheat 50.0 C off until 45.0 C, then swelling (> 39.0 C) off": (
                scenario([450, 500, 470, 451, 450], v=4100, av=4100),
                [False, False, False, False, False]),
            "cold 0.0 C off until 5.0 C, then low swelling below 4000 mV recharges": (
                scenario([100, 0, 40, 50, 60], v=3900, av=3900),
                [True, False, False, False, True]),
            "cold tier: 15.0 C with CC 1000 mA stops, 20.0 C resumes": (
                scenario([200, 160, 150, 190, 200], cc=1000), [True, True, False, False, True]),
            "unplug in swelling, replug at 40.0 C charges (4.9 resets swelling)": (
                scenario([420], v=4100, av=4100) + [(400, 400, NONE, 4100, 4100, 0, 450)]
                + scenario([400], v=4100, av=4100), [False, None, True]),
            "wireless: 45.0 C overheat, 38.0 C limits input to 600 mA": (
                scenario([370, 380, 365, 360], cable=WL, inp=650) + scenario([450], cable=WL, inp=600),
                [True, False, False, True, False]),
        }
        for name, (seq, exp) in fixed.items():
            b = Sec49()
            got_model = [b.poll(*p) for p in seq]
            bad, out = run(exe, [seq])
            drv = [o.split(" ", 1) for o in out]
            ok = got_model == exp and not bad
            print("%s %s" % ("PASS" if ok else "FAIL", name))
            if not ok:
                fails += 1
                print("  expected %s\n  4.9 model %s\n  driver %s" % (exp, got_model, drv))
        # random walks
        rnd = random.Random(a.seed)
        seqs = []
        for _ in range(a.seqs):
            t = rnd.randint(-100, 600)
            tc_off = rnd.randint(-50, 200)
            v = rnd.randint(3600, 4300)
            cable = rnd.choice([USB, USB, USB, WL, NONE])
            cc = rnd.choice([450, 900, 950, 1000, 1400, 1450, 1500])
            inp = rnd.choice([425, 430, 450, 500, 600, 650])
            seq = []
            for _ in range(a.polls):
                if rnd.random() < 0.02:
                    t = rnd.randint(-100, 600)
                else:
                    t += rnd.choice([-20, -10, -5, -1, 0, 0, 1, 5, 10, 20])
                t = max(-200, min(900, t))
                if rnd.random() < 0.05:
                    tc_off = rnd.randint(-50, 200)
                if rnd.random() < 0.03:
                    cable = NONE if cable != NONE else rnd.choice([USB, USB, WL])
                v += rnd.choice([-40, -20, -5, 0, 5, 10, 20, 40])
                v = max(3500, min(4400, v))
                av = v + rnd.randint(-15, 15)
                seq.append((t, t + tc_off, cable, v, av, inp if cable != NONE else 0, cc))
            seqs.append(seq)
        bad, out = run(exe, seqs)
        polls = sum(len(s) for s in seqs)
        stops = sum(1 for o in out if o.startswith("0"))
        reasons = {}
        for o in out:
            if o.startswith("0"):
                k = o.split(" ", 1)[1]
                reasons[k] = reasons.get(k, 0) + 1
        for k, n in sorted(reasons.items(), key=lambda x: -x[1]):
            print("  stop reason %7d  %s" % (n, k))
        print("%s random: %d sequences, %d polls, %d driver stops, %d mismatches" %
              ("PASS" if not bad else "FAIL", len(seqs), polls, stops, len(bad)))
        for p, why in bad[:20]:
            print("  mismatch at %s: %s" % (p, why))
        fails += bool(bad)
        print("kick49-test: %s" % ("PASS" if not fails else "FAIL (%d)" % fails))
        return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
