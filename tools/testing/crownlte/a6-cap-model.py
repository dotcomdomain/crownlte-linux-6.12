#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
crownlte audio A6: host model of the HPOUT2 cap at card registration
(sound/soc/samsung/crownlte/star-a5.c a5_wrap_controls(), a5_limit_readback(),
a5_check_codec(), a5_late_probe()) against the 6.12 ASoC helpers it calls:

  snd_soc_limit_volume(card, name, max)
    -> mc->platform_max = max; return snd_soc_clip_to_platform_max(kctl)
  snd_soc_clip_to_platform_max(kctl)
    -> ret = get(); if < 0 return; clip each channel to platform_max;
       return put()                       (sound/soc/soc-ops.c)
  put() = snd_soc_put_volsw(): writes the register field(s); returns 1 if a
       register changed, 0 if not, < 0 on an I/O error

The eff2-r2 hardware run: the CS47L93 reset value of "HPOUT2 Digital Volume"
is 0x80 (0 dB) > cap 0x30, so the clip changed it, put() returned 1, and the
A5 code (`if (ret)`) treated that as a failure ("limit 48 failed: 1").

Controls: "HPOUT2 Digital Volume" (stereo, field 0..0xbf, cap 0x30) and a
mixer input volume (mono, control range 0..0x40, cap 0x20 = 0 dB). Boot values: below, at, just above, 0x80, and the maximum.
Faults (one at a time, plus none): get() read error, put() write error,
read-back error, a channel register that ignores writes ("stuck"), and an
I/O error in a5_check_codec().

Checks (new logic):
  C1 no fault: the card registers, every channel <= cap, for every boot value
  C2 any fault that leaves the cap unproven: the card is not registered and
     the codec is failed closed (a5_fail_closed: quarantine + rail cut)
  C3 never: card registered with a channel above the cap
Old logic (ret != 0): reproduces the hardware failure exactly when a boot
value is above the cap and no fault is injected.
"""
import itertools
import sys


class IOErr(Exception):
    pass


class Codec:
    def __init__(self, vals, fault):
        self.r = list(vals)
        self.fault = fault
        self.reads = 0

    def read(self, ch, phase):
        if self.fault == ("read_err", phase):
            raise IOErr()
        return self.r[ch]

    def write(self, ch, v):
        if self.fault == ("write_err", None):
            raise IOErr()
        if self.fault == ("stuck", ch):
            return False
        changed = self.r[ch] != v
        self.r[ch] = v
        return changed


def kctl_get(c, nch, phase):
    try:
        return 0, [c.read(ch, phase) for ch in range(nch)]
    except IOErr:
        return -5, None


def kctl_put(c, vals):
    changed = False
    try:
        for ch, v in enumerate(vals):
            changed |= c.write(ch, v)
    except IOErr:
        return -5
    return 1 if changed else 0


def snd_soc_limit_volume(c, nch, cap):
    ret, v = kctl_get(c, nch, "limit")
    if ret < 0:
        return ret
    return kctl_put(c, [min(x, cap) for x in v])


def a5_check_codec(c, nch, cap):
    """read, bring down, re-read (regmap level); 0 or an error"""
    try:
        for ch in range(nch):
            if c.read(ch, "check") <= cap:
                continue
            c.write(ch, cap)
            if c.read(ch, "check") > cap:
                return -5
    except IOErr:
        return -5
    return 0


def register_old(c, nch, cap):
    ret = snd_soc_limit_volume(c, nch, cap)
    if ret:                      # A5: any non-zero is a failure
        return ("refused", False)
    if a5_check_codec(c, nch, cap):
        return ("refused", False)
    return ("registered", False)


def register_new(c, nch, cap):
    ret = snd_soc_limit_volume(c, nch, cap)
    if ret < 0:
        return ("refused", True)
    r, v = kctl_get(c, nch, "readback")      # a5_limit_readback()
    if r < 0 or any(x < 0 or x > cap for x in v):
        return ("refused", True)
    if a5_check_codec(c, nch, cap):
        return ("refused", True)
    return ("registered", False)


def main():
    controls = [("HPOUT2 Digital Volume", 2, 0xbf, 0x30),
                ("HPOUT2L Input 1 Volume", 1, 0x40, 0x20)]
    faults = [None, ("read_err", "limit"), ("write_err", None), ("read_err", "readback"),
              ("stuck", 0), ("stuck", 1), ("read_err", "check")]
    fails = 0
    cases = 0
    old_hw_failures = 0
    old_above_cases = 0
    for name, nch, vmax, cap in controls:
        boots = sorted({0, cap - 1, cap, cap + 1, 0x80 if 0x80 <= vmax else vmax, vmax})
        for vals in itertools.product(boots, repeat=nch):
            for fault in faults:
                if fault and fault[0] == "stuck" and fault[1] >= nch:
                    continue
                cases += 1
                c = Codec(vals, fault)
                outcome, failed_closed = register_new(c, nch, cap)
                above = any(x > cap for x in c.r)
                # every I/O error is a real failure (put() writes even an
                # unchanged value); a stuck register only if it boots above
                unproven = fault is not None and (
                    fault[0] in ("read_err", "write_err") or
                    (fault[0] == "stuck" and vals[fault[1]] > cap))
                # C3
                if outcome == "registered" and above:
                    fails += 1
                    print("C3 FAIL", name, vals, fault, c.r)
                # C1
                if fault is None and (outcome != "registered" or above):
                    fails += 1
                    print("C1 FAIL", name, vals, outcome, c.r)
                # C2
                if unproven and (outcome == "registered" or not failed_closed):
                    fails += 1
                    print("C2 FAIL", name, vals, fault, outcome, failed_closed)
                # old logic, the hardware case
                if fault is None:
                    c2 = Codec(vals, None)
                    o2, _ = register_old(c2, nch, cap)
                    if any(x > cap for x in vals):
                        old_above_cases += 1
                        if o2 == "refused":
                            old_hw_failures += 1
                    elif o2 != "registered":
                        fails += 1
                        print("OLD unexpected", name, vals, o2)
    print("old logic: card refused in %d of %d fault-free boots with a value above the cap"
          " (the eff2-r2 failure), registered in all others" % (old_hw_failures, old_above_cases))
    if old_hw_failures != old_above_cases:
        fails += 1
    print("new logic: %d cases, %d failures" % (cases, fails))
    print("PASS" if not fails else "FAIL")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
