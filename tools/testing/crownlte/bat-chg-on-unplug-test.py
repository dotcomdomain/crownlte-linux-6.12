#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
int15 fix round 6 (chg-49 Sol R4): host test of the G-CHG-RESTART CHG-on
input re-check, on the real mx_chg_restart_on(), mx_chg_on_owed(),
mx_chg_restart() and mx_chg_restart_unbind() of
drivers/power/supply/max77705-ro-battery.c, against a stub charger whose
input can be pulled at an exact register read (between the sample and the
CHG-on write).

Cases: the immediate restart (timer/watchdog/recharge) with an unplug
between its CHG-off and CHG-on; the owed CHG-on (retry) and the CHG-on at
attach with an unplug between the sample and the write; each must leave CHG
off, write no CHG-on and keep the CHG-on owed, then set CHG once the input is
back; the unbind/shutdown restoration keeps its r5 rule (CHG set with the
input confirmed unplugged) and does not leak its exemption; WCIN-only input
valid, CHGIN undervoltage, an INT_OK read failure. Invariant: no CHG-on
write while the charger has no valid input, except the unbind restoration.
Mutants (each must FAIL): the re-check removed, the WCIN branch dropped, the
restoration exemption ignored, the exemption not reset after unbind.
Usage: bat-chg-on-unplug-test.py [--src TREE] [--driver FILE] [--mutants]
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile

DRV = "drivers/power/supply/max77705-ro-battery.c"
FUNCS = ("mx_chg_restart_on", "mx_chg_on_owed", "mx_chg_restart_unbind", "mx_chg_restart")
DEFS = r"#define\s+(MX_RESTART_CHG|MX_ADDR_CHG|CHG_REG_CNFG_00|CHG_REG_CNFG_FIRST|CHG_REG_DTLS_01|CHG_REG_DTLS_00|" \
       r"CHG_REG_INT_OK|INT_OK_CHGIN|INT_OK_WCIN|DTLS00_CHGIN|DTLS00_WCIN|DTLS01_CHG|IN_DTLS_\w+|MX_IN_\w+)\b"


def cut_func(text, name):
    m = re.search(r"^static [^\n]*\b%s\(" % name, text, re.M)
    if not m:
        sys.exit("bat-chg-on-unplug-test: %s not found" % name)
    i = text.index("{", m.end())
    depth = 0
    for j in range(i, len(text)):
        if text[j] == "{":
            depth += 1
        elif text[j] == "}":
            depth -= 1
            if depth == 0:
                return text[m.start():j + 1] + "\n"
    sys.exit("bat-chg-on-unplug-test: unbalanced %s" % name)


HARNESS = r"""
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
typedef unsigned char u8;
typedef unsigned short u16;
#define BIT(n) (1u << (n))
%(defs)s
struct mx_ro {
	u8 chg_cfg0[16];
	unsigned long writes, restarts, restart_fails;
	bool restart_en, restart_off, chg_reinit, chg_on_ok, restart_restore, kick_dead;
	bool t49_rechg_edge;
	u8 in_state;
	const char *kick_why;
	void *adap, *dev;
};
#define dev_err(dev, ...) do { (void)(dev); } while (0)
#define dev_info(dev, ...) do { (void)(dev); } while (0)
#define dev_warn(dev, ...) do { (void)(dev); } while (0)
static int locked;
static void exynos9810_max77705_chg_cnfg00_lock(void) { locked++; }
static void exynos9810_max77705_chg_cnfg00_unlock(void) { locked--; }
/* the charger */
static u8 cnfg00, dtls1, int_ok, dtls0;
static int pull_at_read = -1, reads_c00, int_ok_fail, on_writes, bad_on_writes, restore_on_writes;
/* set by the test around the unbind/shutdown restoration call only */
static int expect_restore;
static const u8 PROBE = 0x15;		/* WDTEN | BUCK | CHG */
static bool input_valid(void)
{
	return ((int_ok & INT_OK_CHGIN) && DTLS00_CHGIN(dtls0) == IN_DTLS_VALID) ||
	       ((int_ok & INT_OK_WCIN) && DTLS00_WCIN(dtls0) == IN_DTLS_VALID);
}
static void plug(void) { int_ok = INT_OK_CHGIN; dtls0 = (u8)(IN_DTLS_VALID << 5); }
static void unplug(void) { int_ok = 0; dtls0 = 0; }
static int mx_read_u8(struct mx_ro *m, u16 addr, u8 reg, u8 *v)
{
	(void)m; (void)addr;
	if (reg == CHG_REG_CNFG_00) {
		if (++reads_c00 == pull_at_read)
			unplug();		/* the cable is pulled right after this read */
		*v = cnfg00;
	} else if (reg == CHG_REG_DTLS_01) {
		*v = dtls1;
	} else if (reg == CHG_REG_INT_OK) {
		if (int_ok_fail)
			return -5;
		*v = int_ok;
	} else if (reg == CHG_REG_DTLS_00) {
		*v = dtls0;
	} else {
		*v = 0;
	}
	return 0;
}
static int mx_chg_restart_write(void *adap, u8 v, bool on)
{
	(void)adap;
	if (on) {
		on_writes++;
		if (!input_valid()) {
			if (expect_restore)
				restore_on_writes++;
			else
				bad_on_writes++;
		}
		cnfg00 = v | MX_RESTART_CHG;
	} else {
		cnfg00 = v & ~MX_RESTART_CHG;
	}
	return 0;
}
%(body)s
static int fails;
#define CHECK(c, what) do { if (!(c)) { fails++; printf("FAIL %%s\n", what); } } while (0)
static struct mx_ro m;
static void reset(void)
{
	memset(&m, 0, sizeof(m));
	m.chg_cfg0[CHG_REG_CNFG_00 - CHG_REG_CNFG_FIRST] = PROBE;
	m.restart_en = true;
	cnfg00 = PROBE; dtls1 = 0; plug();
	pull_at_read = -1; reads_c00 = 0; int_ok_fail = 0;
	on_writes = restore_on_writes = 0;	/* bad_on_writes counts over the whole run */
}
int main(void)
{
	/* B: the immediate restart with the input present: CHG off, CHG on, restart counted */
	reset(); dtls1 = 0x0b;
	mx_chg_restart(&m);
	CHECK(cnfg00 == PROBE && !m.restart_off && m.restarts == 1 && on_writes == 1, "B immediate restart, input present");

	/* A: the immediate restart, cable pulled between its CHG off and its CHG on */
	reset(); dtls1 = 0x0b; pull_at_read = 3;	/* read 1 before off, 2 read-back, 3 in mx_chg_restart_on() */
	mx_chg_restart(&m);
	CHECK(cnfg00 == (PROBE & ~MX_RESTART_CHG), "A immediate: CHG stays off after an unplug before CHG on");
	CHECK(m.restart_off && m.restart_fails == 1 && on_writes == 0, "A immediate: no CHG-on write, still owed");
	plug(); pull_at_read = -1;		/* the cable is back; the next allowed poll */
	CHECK(mx_chg_on_owed(&m, "retry") == NULL && cnfg00 == PROBE && !m.restart_off, "A then: the owed CHG-on sets CHG");

	/* C: the owed CHG-on (retry), cable pulled between the sample and the write */
	reset(); m.restart_off = true; cnfg00 = PROBE & ~MX_RESTART_CHG; pull_at_read = 1;
	CHECK(mx_chg_on_owed(&m, "retry") != NULL, "C owed: reports the CHG-on not done");
	CHECK(cnfg00 == (PROBE & ~MX_RESTART_CHG) && m.restart_off && on_writes == 0, "C owed: CHG off, still owed, no write");
	plug(); pull_at_read = -1;
	CHECK(mx_chg_on_owed(&m, "retry") == NULL && cnfg00 == PROBE && !m.restart_off, "C then: CHG set with the input back");

	/* D: the CHG-on at attach (CHG left cleared over an unplug), pulled again before the write */
	reset(); m.chg_reinit = true; cnfg00 = PROBE & ~MX_RESTART_CHG; pull_at_read = 1;
	CHECK(mx_chg_on_owed(&m, "attach") != NULL, "D attach: reports the CHG-on not done");
	CHECK(cnfg00 == (PROBE & ~MX_RESTART_CHG) && m.restart_off && on_writes == 0, "D attach: CHG off, owed, no write");

	/* E: unbind/shutdown restoration keeps its r5 rule: input confirmed unplugged -> CHG set */
	reset(); m.restart_off = true; cnfg00 = PROBE & ~MX_RESTART_CHG; unplug(); m.in_state = MX_IN_UNPLUGGED;
	expect_restore = 1;
	mx_chg_restart_unbind(&m);
	expect_restore = 0;
	CHECK(cnfg00 == PROBE && !m.restart_off && on_writes == 1, "E unbind: CHG restored with the input unplugged");
	CHECK(!m.restart_restore, "E unbind: the exemption is reset after the restoration");
	/* G: the exemption does not leak into a later owed CHG-on */
	m.restart_off = true; cnfg00 = PROBE & ~MX_RESTART_CHG; unplug();
	mx_chg_on_owed(&m, "retry");
	CHECK(cnfg00 == (PROBE & ~MX_RESTART_CHG) && m.restart_off, "G after unbind: no CHG-on without input");

	/* F: input variants at the re-read */
	reset(); m.restart_off = true; cnfg00 = PROBE & ~MX_RESTART_CHG;
	int_ok = INT_OK_WCIN; dtls0 = (u8)(IN_DTLS_VALID << 3);	/* wireless only */
	CHECK(mx_chg_on_owed(&m, "retry") == NULL && cnfg00 == PROBE, "F WCIN-only valid input: CHG set");
	reset(); m.restart_off = true; cnfg00 = PROBE & ~MX_RESTART_CHG;
	int_ok = INT_OK_CHGIN; dtls0 = (u8)(IN_DTLS_UV << 5);	/* CHGIN undervoltage */
	mx_chg_on_owed(&m, "retry");
	CHECK(cnfg00 == (PROBE & ~MX_RESTART_CHG) && m.restart_off, "F CHGIN undervoltage: CHG stays off, owed");
	reset(); m.restart_off = true; cnfg00 = PROBE & ~MX_RESTART_CHG; int_ok_fail = 1;
	mx_chg_on_owed(&m, "retry");
	CHECK(cnfg00 == (PROBE & ~MX_RESTART_CHG) && m.restart_off && on_writes == 0, "F INT_OK unreadable: no write, owed");

	CHECK(bad_on_writes == 0, "invariant: no CHG-on write without a valid input (outside the unbind restoration)");
	CHECK(locked == 0, "the lock is balanced");
	printf("bat-chg-on-unplug-test: %%d failures (bad CHG-on writes %%d)\n", fails, bad_on_writes);
	return fails ? 1 : 0;
}
"""

MUTANTS = {
    "no-recheck": ("if (!m->restart_restore) {", "if (0) {"),
    "wcin-dropped": ("\t\t\t    !((iok & INT_OK_WCIN) && DTLS00_WCIN(d0) == IN_DTLS_VALID))",
                     "\t\t\t    1)"),
    "restore-checked": ("if (!m->restart_restore) {", "if (1) {"),
    "restore-not-reset": ("\t\tmx_chg_on_owed(m, \"unbind\");\n\t\tm->restart_restore = false;",
                          "\t\tmx_chg_on_owed(m, \"unbind\");"),
}


def build_run(text, tmp, tag):
    defs = "\n".join(l for l in text.splitlines() if re.match(DEFS, l))
    body = "".join(cut_func(text, n) for n in FUNCS)
    c = HARNESS % dict(defs=defs, body=body)
    cf = os.path.join(tmp, "t-%s.c" % tag)
    open(cf, "w").write(c)
    exe = os.path.join(tmp, "t-%s" % tag)
    r = subprocess.run(["cc", "-O1", "-Wall", "-Werror", "-Wno-unused-function", "-o", exe, cf],
                       capture_output=True, text=True)
    if r.returncode:
        return 2, "build failed: " + r.stderr[-400:]
    r = subprocess.run([exe], capture_output=True, text=True)
    return r.returncode, r.stdout.strip()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", default=".")
    ap.add_argument("--driver")
    ap.add_argument("--mutants", action="store_true")
    a = ap.parse_args()
    text = open(a.driver or os.path.join(a.src, DRV)).read()
    with tempfile.TemporaryDirectory() as tmp:
        rc, out = build_run(text, tmp, "tree")
        print(out)
        if rc:
            print("bat-chg-on-unplug-test: FAIL")
            return 1
        if a.mutants:
            caught = 0
            for name, (o, n) in MUTANTS.items():
                if text.count(o) != 1:
                    sys.exit("mutant %s: anchor count %d" % (name, text.count(o)))
                mrc, mout = build_run(text.replace(o, n), tmp, name)
                ok = mrc != 0
                caught += ok
                print("mutant %s: %s (%s)" % (name, "caught" if ok else "NOT caught", mout.splitlines()[-1] if mout else ""))
            print("bat-chg-on-unplug-test mutants: %d of %d caught" % (caught, len(MUTANTS)))
            if caught != len(MUTANTS):
                return 1
        print("bat-chg-on-unplug-test: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
