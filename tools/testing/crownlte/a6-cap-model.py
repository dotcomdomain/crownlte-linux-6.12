#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
crownlte audio A6 r1: host model of the HPOUT2 cap at card registration
(sound/soc/samsung/crownlte/star-a5.c: a5_wrap_controls(), a5_limit_readback(),
a5_check_codec(A5_CHK_FIX), a5_check_codec(A5_HW_EXACT), a5_late_probe()) with
its real callers and helpers:

  snd_soc_limit_volume(card, name, max)
    -> mc->platform_max = max; return snd_soc_clip_to_platform_max(kctl)
  snd_soc_clip_to_platform_max(kctl)
    -> ret = get(); if < 0 return; clip each channel; return put()
  get() = snd_soc_get_volsw(): regmap_read(), i.e. the regmap CACHE
  put() = snd_soc_put_volsw(): regmap_update_bits() per channel; returns 1
       when a register changed, 0 if not, < 0 on an I/O error
  regmap write: the cache is updated first, then the SPI write; an SPI
       error returns -EIO (cache already updated); a codec that ignores the
       write returns 0 with the hardware unchanged ("ignored write")
  regmap_read_bypassed(): the HARDWARE value
  snd_soc_card_late_probe(): only a negative late_probe() return is an
       error; a positive one is accepted and the bind goes on
  snd_card_register(): with static ALSA minors the 4.9 PCM table fails
       (-EBUSY, capture device 9 on /dev/snd/timer's minor 33)

Two controls in a5_wraps[] order: "HPOUT2 Digital Volume" (stereo, 0..0xbf,
cap 0x30) and a mixer input volume (mono, 0..0x40, cap 0x20). Boot values
(hardware = cache at boot): below, at, just above, 0x80 and the maximum.
Faults, one at a time: get() error in the limit or in the read-back, a write
error, a cached read error in the register check, a bypassed read error, and
a channel whose writes the codec ignores.

Variants:
  A5     int13 (the hardware run): `if (ret)` on the limit; late_probe returns
         the positive value, ASoC accepts it (the rest of late_probe skipped)
  A6     ea5b28cf5: only < 0 fails, read-back through get() (cache), register
         check (cache), fail closed
  A6r1   + the hardware check, cache bypassed (equal to the cache, within
         the cap), fail closed
each with static or dynamic ALSA minors.

Checks on A6r1 with dynamic minors (the fix):
  C1 no fault: registered, hardware and cache within the cap everywhere
  C2 a fault that leaves the hardware cap unproven (any I/O error; an
     ignored write on a channel that booted above the cap): not registered,
     failed closed
  C3 never registered with a hardware value above the cap
Reported, as evidence:
  - A5 + static minors: every fault-free boot refused by snd_card_register()
    (-EBUSY), also the ones with every value within the cap: the refusal in
    the hardware run came from the minors, not from the cap;
  - A5 + dynamic minors: fault-free boots above the cap register with the
    later controls never limited and the register check skipped;
  - A6 + dynamic minors: an ignored write on a channel booted above the cap
    registers the card with the hardware above the cap (Sol A6 R1-S1);
  - A6r1 + static minors: still refused (-EBUSY): the minors fix is needed.
"""
import itertools
import sys

CONTROLS = [("HPOUT2 Digital Volume", 2, 0xbf, 0x30), ("HPOUT2L Input 1 Volume", 1, 0x40, 0x20)]


class Codec:
    def __init__(self, boot, fault):
        self.cache = [list(v) for v in boot]
        self.hw = [list(v) for v in boot]
        self.fault = fault

    def fail(self, *what):
        return self.fault is not None and self.fault[:len(what)] == what

    def get(self, c, phase):
        if self.fail("get_err", phase, c):
            return -5, None
        return 0, list(self.cache[c])

    def write(self, c, ch, v):
        """regmap_update_bits(): 0 or -EIO; cache first"""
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
        for c, (_, nch, _, cap) in enumerate(CONTROLS):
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
        for c, (_, nch, _, cap) in enumerate(CONTROLS):
            for ch in range(nch):
                v = cd.read_cached(c, ch)
                hw = cd.read_hw(c, ch)
                if hw > cap or hw != v:
                    return -5
    except IOError:
        return -5
    return 0


def late_probe(cd, variant):
    """(ret, failed_closed, limited_controls, checked)"""
    limited = 0
    for c in range(len(CONTROLS)):
        ret = limit_volume(cd, c)
        if variant == "A5":
            if ret:
                return ret, False, limited, False     # returned as is
        else:
            if ret < 0:
                return ret, True, limited, False
            r, v = cd.get(c, "readback")
            if r < 0 or any(x > CONTROLS[c][3] for x in v):
                return -5, True, limited, False
        limited += 1
    if check_fix(cd):
        return -5, variant != "A5", limited, False
    if variant == "A6r1" and check_hw_exact(cd):
        return -5, True, limited, True
    return 0, False, limited, True


def bind(cd, variant, dynamic):
    """snd_soc_bind_card() around late_probe; returns an outcome dict"""
    ret, fc, limited, checked = late_probe(cd, variant)
    o = {"failed_closed": fc, "limited": limited, "checked": checked, "late_ret": ret}
    if ret < 0:                     # snd_soc_card_late_probe(): only < 0 is an error
        o["registered"] = False
        return o
    if not dynamic:                 # snd_card_register(): the 4.9 PCM table, static minors
        o["registered"] = False
        o["ebusy"] = True
        return o
    o["registered"] = True
    return o


def boots():
    sets = []
    for _, nch, vmax, cap in CONTROLS:
        vals = sorted({0, cap - 1, cap, cap + 1, min(0x80, vmax), vmax})
        sets.append([list(t) for t in itertools.product(vals, repeat=nch)])
    for a in sets[0]:
        for b in sets[1]:
            yield [a, b]


def faults():
    yield None
    for c in range(len(CONTROLS)):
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
    return True     # every I/O error is a real failure


def above(cd):
    return any(x > CONTROLS[c][3] for c in range(len(CONTROLS)) for x in cd.hw[c])


def main():
    fails = 0
    n = 0
    a5_static_refused = a5_static_total = 0
    a5_dyn_skipped = 0
    a6_ignored_above = 0
    r1_static_refused = 0
    for boot in boots():
        boot_above = any(x > CONTROLS[c][3] for c in range(len(CONTROLS)) for x in boot[c])
        for fault in faults():
            n += 1
            # the fix: A6r1 with dynamic minors
            cd = Codec(boot, fault)
            o = bind(cd, "A6r1", True)
            if o["registered"] and above(cd):
                fails += 1
                print("C3 FAIL", boot, fault, cd.hw)
            if fault is None and (not o["registered"] or above(cd)):
                fails += 1
                print("C1 FAIL", boot, o, cd.hw)
            if unproven(boot, fault) and (o["registered"] or not o["failed_closed"]):
                fails += 1
                print("C2 FAIL", boot, fault, o)
            # evidence
            if fault is None:
                a5_static_total += 1
                if not bind(Codec(boot, None), "A5", False)["registered"]:
                    a5_static_refused += 1
                o5 = bind(Codec(boot, None), "A5", True)
                if boot_above and o5["registered"] and \
                        (o5["limited"] < len(CONTROLS) or not o5["checked"]):
                    a5_dyn_skipped += 1
                if not bind(Codec(boot, None), "A6r1", False)["registered"]:
                    r1_static_refused += 1
            if fault and fault[0] == "ignored" and unproven(boot, fault):
                cd6 = Codec(boot, fault)
                if bind(cd6, "A6", True)["registered"] and above(cd6):
                    a6_ignored_above += 1
    print("A5 + static minors: %d of %d fault-free boots refused by snd_card_register() (-EBUSY),"
          " within-cap boots included" % (a5_static_refused, a5_static_total))
    print("A5 + dynamic minors: %d fault-free above-cap boots registered with controls left"
          " unlimited and the register check skipped" % a5_dyn_skipped)
    print("A6 (ea5b28cf5) + dynamic minors: %d ignored-write cases registered with the hardware"
          " above the cap" % a6_ignored_above)
    print("A6r1 + static minors: %d of %d fault-free boots refused (-EBUSY)" %
          (r1_static_refused, a5_static_total))
    if a5_static_refused != a5_static_total or not a5_dyn_skipped or not a6_ignored_above or \
            r1_static_refused != a5_static_total:
        fails += 1
        print("evidence FAIL: the model no longer reproduces the known defects")
    print("A6r1 + dynamic minors: %d cases, %d failures" % (n, fails))
    print("PASS" if not fails else "FAIL")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
