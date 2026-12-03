#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
crownlte audio A6 r2: host model of the HPOUT2 cap and the output gate at card
registration (sound/soc/samsung/crownlte/star-a5.c: a5_wrap_controls(),
a5_limit_readback(), a5_check_codec(A5_CHK_FIX / A5_HW_EXACT),
a5_late_probe()) with its real callers and helpers:

  snd_soc_limit_volume() -> snd_soc_clip_to_platform_max(): get(), clip,
       return put()
  get() = snd_soc_get_volsw(): the regmap CACHE
  put() = snd_soc_put_volsw(): regmap_update_bits() per channel; 1 when a
       register changed, 0 if not, < 0 on an I/O error
  regmap write: the cache first, then the SPI write; an SPI error returns
       -EIO (cache already updated); a codec that ignores the write returns
       0 with the hardware unchanged ("ignored write")
  regmap_read_bypassed(): the HARDWARE value
  snd_soc_card_get_kcontrol(): a component control exists from the
       component probe on; a DAPM widget kcontrol (the output gate's mixer
       source muxes) only after snd_soc_dapm_new_widgets(), which
       snd_soc_bind_card() calls AFTER late_probe (A6 r2, the audio-a6 r1
       hardware run: "control "HPOUT1L Input 1" not found")
  snd_soc_card_late_probe(): only a negative late_probe() return is an error
  snd_card_register(): with static ALSA minors the 4.9 PCM table fails

Controls, in a5_wraps[] order: "HPOUT2 Digital Volume" (stereo, cap 0x30,
component), a mixer input volume (mono, cap 0x20, component), and an
output-gate mixer source "HPOUT1L Input 1" (DAPM mux kcontrol, register
limit 0 = None). Boot values (hardware = cache): below, at, above the limit,
0x80 and the maximum. Faults, one at a time: get() error in the limit or the
read-back, write error, cached / bypassed read error, an ignored write per
channel, and a name that does not exist ("missing").

Variants:
  A5     int13: `if (ret)` on the limit, every lookup in late_probe
  A6r1   audio-a6 r1 (40eabf4af): < 0 only, read-back, cache and hardware
         checks, fail closed; every lookup in late_probe (the gate's DAPM
         kcontrol does not exist yet)
  A6r2   + the two phases: component controls, checks, the DAPM widgets
         created, the gate wrapped, the checks again
  A6r2-nohw   A6r2 without the hardware check (evidence for Sol A6 R1-S1)
each with static or dynamic ALSA minors.

Checks on A6r2 with dynamic minors (the fix):
  C1 no fault: registered, hardware and cache within the limits everywhere
  C2 a fault that leaves the hardware limits unproven (any I/O error, an
     ignored write on a channel that booted above its limit, a missing
     name): not registered, failed closed
  C3 never registered with a hardware value above its limit
Evidence the model must keep reproducing (it fails otherwise):
  E1 A6r1: every fault-free boot fails closed at the gate lookup (the r1
     hardware run)
  E2 A5 + static minors: every fault-free boot refused
  E3 A5 + dynamic minors: above-cap boots register with the cap stage
     skipped (late_probe returned 1 before any further lookup)
  E4 A6r2-nohw: an ignored write on a channel booted above the cap
     registers the card with the hardware above the cap
  E5 A6r2 + static minors: every fault-free boot refused (-EBUSY)
"""
import itertools
import sys

# (name, channels, max, limit, kind, rule)
CONTROLS = [("HPOUT2 Digital Volume", 2, 0xbf, 0x30, "component", "vol"),
            ("HPOUT2L Input 1 Volume", 1, 0x40, 0x20, "component", "vol"),
            ("HPOUT1L Input 1", 1, 0xff, 0x00, "dapm", "none")]


class Codec:
    def __init__(self, boot, fault):
        self.cache = [list(v) for v in boot]
        self.hw = [list(v) for v in boot]
        self.fault = fault
        self.widgets = False

    def fail(self, *what):
        return self.fault is not None and self.fault[:len(what)] == what

    def lookup(self, c):
        """snd_soc_card_get_kcontrol()"""
        if self.fail("missing", c):
            return False
        return CONTROLS[c][4] == "component" or self.widgets

    def get(self, c, phase):
        if self.fail("get_err", phase, c):
            return -5, None
        return 0, list(self.cache[c])

    def write(self, c, ch, v):
        self.cache[c][ch] = v
        if self.fail("write_err", c):
            return -5
        if not self.fail("ignored", c, ch):
            self.hw[c][ch] = v
        return 0

    def put(self, c, vals):
        changed = False
        for ch, v in enumerate(vals):
            old = self.cache[c][ch]
            if self.write(c, ch, v):
                return -5
            changed |= old != v
        return 1 if changed else 0

    def read_cached(self, c, ch):
        if self.fail("check_read_err"):
            raise IOError
        return self.cache[c][ch]

    def read_hw(self, c, ch):
        if self.fail("hw_read_err"):
            raise IOError
        return self.hw[c][ch]


def limit_volume(cd, c):
    ret, v = cd.get(c, "limit")
    if ret < 0:
        return ret
    return cd.put(c, [min(x, CONTROLS[c][3]) for x in v])


def check_fix(cd):
    try:
        for c, (_, nch, _, cap, _, _) in enumerate(CONTROLS):
            for ch in range(nch):
                if cd.read_cached(c, ch) <= cap:
                    continue
                if cd.write(c, ch, cap):
                    return -5
                if cd.read_cached(c, ch) > cap:
                    return -5
    except IOError:
        return -5
    return 0


def check_hw_exact(cd):
    try:
        for c, (_, nch, _, cap, _, _) in enumerate(CONTROLS):
            for ch in range(nch):
                v = cd.read_cached(c, ch)
                hw = cd.read_hw(c, ch)
                if hw > cap or hw != v:
                    return -5
    except IOError:
        return -5
    return 0


def wrap(cd, c, a5):
    """one a5_wraps[] entry: lookup, (vol) limit and read-back. ret, failed_closed"""
    if not cd.lookup(c):
        return -2, not a5                   # -ENOENT; A6+: fail closed
    if CONTROLS[c][5] != "vol":
        return 0, False
    ret = limit_volume(cd, c)
    if a5:
        return ret, False                   # `if (ret)`: returned as is
    if ret < 0:
        return ret, True
    r, v = cd.get(c, "readback")
    if r < 0 or any(x > CONTROLS[c][3] for x in v):
        return -5, True
    return 0, False


def late_probe(cd, variant):
    """(ret, failed_closed, wrapped, checked)"""
    a5 = variant == "A5"
    phased = variant.startswith("A6r2")
    hw = variant in ("A6r1", "A6r2")
    order = [c for c in range(len(CONTROLS)) if not phased or CONTROLS[c][4] == "component"]
    wrapped = 0
    for c in order:
        ret, fc = wrap(cd, c, a5)
        if ret:
            return ret, fc, wrapped, False
        wrapped += 1
    if check_fix(cd):
        return -5, not a5, wrapped, False
    if hw and check_hw_exact(cd):
        return -5, True, wrapped, True
    if phased:
        cd.widgets = True                   # snd_soc_dapm_new_widgets()
        for c in range(len(CONTROLS)):
            if CONTROLS[c][4] != "dapm":
                continue
            ret, fc = wrap(cd, c, a5)
            if ret:
                return ret, fc, wrapped, False
            wrapped += 1
        if check_fix(cd) or (hw and check_hw_exact(cd)):
            return -5, True, wrapped, True
    return 0, False, wrapped, True


def bind(cd, variant, dynamic):
    ret, fc, wrapped, checked = late_probe(cd, variant)
    o = {"failed_closed": fc, "wrapped": wrapped, "checked": checked, "late_ret": ret}
    if ret < 0:
        o["registered"] = False
        return o
    o["registered"] = dynamic               # static minors: snd_card_register() -EBUSY
    return o


def boots():
    sets = []
    for _, nch, vmax, cap, _, _ in CONTROLS:
        vals = sorted({0, max(cap - 1, 0), cap, cap + 1, min(0x80, vmax), vmax})
        sets.append([list(t) for t in itertools.product(vals, repeat=nch)])
    for combo in itertools.product(*sets):
        yield [list(x) for x in combo]


def faults():
    yield None
    for c in range(len(CONTROLS)):
        yield ("missing", c)
        if CONTROLS[c][5] == "vol":
            yield ("get_err", "limit", c)
            yield ("get_err", "readback", c)
            yield ("write_err", c)
        for ch in range(CONTROLS[c][1]):
            yield ("ignored", c, ch)
    yield ("check_read_err",)
    yield ("hw_read_err",)


def unproven(boot, fault):
    if fault is None:
        return False
    if fault[0] == "ignored":
        c, ch = fault[1], fault[2]
        return boot[c][ch] > CONTROLS[c][3]
    return True     # every I/O error and every missing name


def above(cd):
    return any(x > CONTROLS[c][3] for c in range(len(CONTROLS)) for x in cd.hw[c])


def main():
    fails = n = total = 0
    e = {"E1": 0, "E2": 0, "E3": 0, "E4": 0, "E5": 0, "missing": 0}
    for boot in boots():
        vol_above = any(x > CONTROLS[c][3] for c in range(2) for x in boot[c])
        for fault in faults():
            n += 1
            cd = Codec(boot, fault)
            o = bind(cd, "A6r2", True)
            if o["registered"] and above(cd):
                fails += 1
                print("C3 FAIL", boot, fault, cd.hw)
            if fault is None and (not o["registered"] or above(cd)):
                fails += 1
                print("C1 FAIL", boot, o, cd.hw)
            if unproven(boot, fault) and (o["registered"] or not o["failed_closed"]):
                fails += 1
                print("C2 FAIL", boot, fault, o)
            if fault and fault[0] == "missing":
                e["missing"] += not o["registered"] and o["failed_closed"]
            if fault is None:
                total += 1
                r1 = bind(Codec(boot, None), "A6r1", True)
                e["E1"] += not r1["registered"] and r1["failed_closed"] and r1["late_ret"] == -2
                e["E2"] += not bind(Codec(boot, None), "A5", False)["registered"]
                o5 = bind(Codec(boot, None), "A5", True)
                e["E3"] += vol_above and o5["registered"] and o5["wrapped"] < len(CONTROLS)
                e["E5"] += not bind(Codec(boot, None), "A6r2", False)["registered"]
            if fault and fault[0] == "ignored" and CONTROLS[fault[1]][5] == "vol" and \
                    unproven(boot, fault):
                cdn = Codec(boot, fault)
                if bind(cdn, "A6r2-nohw", True)["registered"] and above(cdn):
                    e["E4"] += 1
    nmissing = sum(1 for f in faults() if f and f[0] == "missing") * (n // len(list(faults())))
    print("E1 A6r1 (the hardware run): %d of %d fault-free boots fail closed at the gate lookup"
          " (-ENOENT)" % (e["E1"], total))
    print("E2 A5 + static minors: %d of %d fault-free boots refused" % (e["E2"], total))
    print("E3 A5 + dynamic minors: %d above-cap boots register with the cap stage skipped" % e["E3"])
    print("E4 A6r2 without the hardware check: %d ignored-write cases register above the cap" %
          e["E4"])
    print("E5 A6r2 + static minors: %d of %d fault-free boots refused (-EBUSY)" % (e["E5"], total))
    print("missing name: %d of %d cases fail closed, card not registered" % (e["missing"], nmissing))
    if e["E1"] != total or e["E2"] != total or not e["E3"] or not e["E4"] or \
            e["E5"] != total or e["missing"] != nmissing:
        fails += 1
        print("evidence FAIL: the model no longer reproduces the known defects")
    print("A6r2 + dynamic minors: %d cases, %d failures" % (n, fails))
    print("PASS" if not fails else "FAIL")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
