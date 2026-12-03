#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
int15 fix round 3 (Sol R3, closed-gate leftover): host test of the battery
monitor's read-only closed-gate boost warning, mx_otg_closed_check() in
drivers/power/supply/max77705-ro-battery.c, compiled from the real source.

Checks: with G-OTG closed (gate state 0) and CNFG_00 OTG|BOOST set, exactly
one warning per boot (also across a rebind, s4) with the register value and "left unchanged: gate
closed"; nothing with the gate armed (1) or not decided (-EAGAIN), or with
the boost bits clear; and NO charger write in any case (the write functions
the driver has are stubbed and counted). Mutants (each must FAIL): the
helper writes CNFG_00, the once-per-boot flag dropped, the flag kept per
instance (s4), a warning while the gate is not decided.
Usage: bat-otg-closed-test.py [--src TREE] [--mutants]
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile

DRV = "drivers/power/supply/max77705-ro-battery.c"


def cut_func(text, name):
    m = re.search(r"^static [^\n]*\b%s\(" % name, text, re.M)
    if not m:
        sys.exit("bat-otg-closed-test: %s not found" % name)
    i = text.index("{", m.end())
    depth = 0
    for j in range(i, len(text)):
        if text[j] == "{":
            depth += 1
        elif text[j] == "}":
            depth -= 1
            if depth == 0:
                return text[m.start():j + 1] + "\n"
    sys.exit("bat-otg-closed-test: unbalanced %s" % name)


HARNESS = r"""
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
typedef unsigned char u8;
#define BIT(n) (1u << (n))
%(defs)s
struct mx_ro { void *dev, *adap; };
static int gate, warns, writes;
static char last[256];
static int exynos9810_max77705_otg_gate_state(void) { return gate; }
/* the driver's charger write paths, counted: the helper must call none */
static int mx_chg_restart_write(void *adap, u8 v, bool on) { (void)adap; (void)v; (void)on; writes++; return 0; }
#define dev_warn(dev, ...) do { (void)(dev); warns++; snprintf(last, sizeof(last), __VA_ARGS__); } while (0)
%(once)s
%(body)s
static int fails;
#define CHECK(c, what) do { if (!(c)) { fails++; printf("FAIL %%s\n", what); } } while (0)
int main(void)
{
	struct mx_ro m = { 0 };
	static const int gates[] = { 0, 1, -EAGAIN };
	int i, v;

	(void)mx_chg_restart_write;
	/* closed, boost on: one warning with the value, then never again */
	gate = 0;
	mx_otg_closed_check(&m, 0x1f);
	CHECK(warns == 1, "closed gate, OTG|BOOST set: one warning");
	CHECK(strstr(last, "left unchanged: gate closed") != NULL, "warning says left unchanged: gate closed");
	CHECK(strstr(last, "CNFG_00 1f") != NULL, "warning carries the register value");
	for (i = 0; i < 100; i++)
		mx_otg_closed_check(&m, 0x1f);
	CHECK(warns == 1, "once per boot");
	/* s4 (Sol R4-S13): a rebind allocates a new instance: still no second warning */
	{
		struct mx_ro rebound = { 0 };

		mx_otg_closed_check(&rebound, 0x1f);
		CHECK(warns == 1, "once per boot across a rebind (new instance)");
	}
	/* every gate state and CNFG_00 value on a fresh boot: warn only closed + a boost bit */
	for (i = 0; i < 3; i++)
		for (v = 0; v < 256; v++) {
			struct mx_ro b = { 0 };
			int w0 = warns;

			gate = gates[i];
			mx_otg_closed_warned = false;	/* a fresh boot */
			mx_otg_closed_check(&b, (u8)v);
			if ((warns - w0) != (gate == 0 && (v & 0x0a) ? 1 : 0)) {
				fails++;
				printf("FAIL gate %%d CNFG_00 %%02x: %%d warnings\n", gate, v, warns - w0);
			}
		}
	CHECK(writes == 0, "no charger write in any case");
	printf("bat-otg-closed-test: %%d warnings, %%d writes, %%d failures\n", warns, writes, fails);
	return fails ? 1 : 0;
}
"""

MUTANTS = {
    "writes-cnfg00": ("mx_otg_closed_warned = true;",
                      "mx_otg_closed_warned = true;\n\tmx_chg_restart_write(m->adap, cnfg00 & ~CNFG00_OTG_BOOST, false);"),
    "not-once": ("mx_otg_closed_warned = true;", ";"),
    "per-instance": ("if (mx_otg_closed_warned ||", "if (m->otg_once ||"),
    "warns-undecided": ("exynos9810_max77705_otg_gate_state() != 0", "exynos9810_max77705_otg_gate_state() > 0"),
}


def run(text, tmp, tag):
    defs = "\n".join(l for l in text.splitlines() if re.match(r"#define\s+CNFG00_\w+", l))
    m = re.search(r"^static bool mx_otg_closed_warned;$", text, re.M)
    if not m:
        sys.exit("bat-otg-closed-test: the static once flag is missing")
    body = cut_func(text, "mx_otg_closed_check")
    if "m->otg_once" in body:
        body = body.replace("mx_otg_closed_warned = true;", "m->otg_once = true;")
        c = HARNESS.replace("struct mx_ro { void *dev, *adap; };",
                            "struct mx_ro { void *dev, *adap; bool otg_once; };")
    else:
        c = HARNESS
    c = c % dict(defs=defs, once="static bool mx_otg_closed_warned;", body=body)
    cf = os.path.join(tmp, "t-%s.c" % tag)
    open(cf, "w").write(c)
    exe = os.path.join(tmp, "t-%s" % tag)
    r = subprocess.run(["cc", "-O1", "-Wall", "-Werror", "-Wno-unused-function", "-o", exe, cf],
                       capture_output=True, text=True)
    if r.returncode:
        return 2, "build failed: " + r.stderr[-300:]
    r = subprocess.run([exe], capture_output=True, text=True)
    return r.returncode, r.stdout.strip().splitlines()[-1] if r.stdout.strip() else ""


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", default=".")
    ap.add_argument("--mutants", action="store_true")
    a = ap.parse_args()
    text = open(os.path.join(a.src, DRV)).read()
    with tempfile.TemporaryDirectory() as tmp:
        rc, line = run(text, tmp, "tree")
        print(line)
        if rc:
            print("bat-otg-closed-test: FAIL")
            return 1
        if a.mutants:
            caught = 0
            for name, (o, n) in MUTANTS.items():
                assert text.count(o) == 1, (name, text.count(o))
                mrc, mline = run(text.replace(o, n), tmp, name)
                ok = mrc != 0
                caught += ok
                print("mutant %s: %s (%s)" % (name, "caught" if ok else "NOT caught", mline))
            print("bat-otg-closed-test mutants: %d of %d caught" % (caught, len(MUTANTS)))
            if caught != len(MUTANTS):
                return 1
        print("bat-otg-closed-test: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
