#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Host test of the exynos9810 EINT wake mask and filter helpers
# (drivers/pinctrl/samsung/pinctrl-exynos.c, between e9810-pure-begin/-end;
# Documentation/crownlte/sensors-s3.md). Compiles the real helpers and checks
# them against the 4.9 layout: PMU 0x60c bit 2 * eint_offset + pin, FLTCON
# bytes 0xc0 (digital) / 0x80 (analog).
# Usage: tools/testing/crownlte/e9810-eint-test.sh   (from the kernel tree)
set -eu
t=$(mktemp -d)
trap "rm -rf $t" EXIT
python3 - drivers/pinctrl/samsung/pinctrl-exynos.c "$t/pure.h" <<'PY'
import sys
s = open(sys.argv[1]).read()
a = s.index("/* e9810-pure-begin")
b = s.index("/* e9810-pure-end */")
open(sys.argv[2], "w").write(s[a:b])
PY
cat > "$t/t.c" <<'C'
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
typedef uint32_t u32;
typedef uint8_t u8;
#include <errno.h>
#include <string.h>
#include "pure.h"

/*
 * Fake PMU 0x60c (R1-S2): a register, a call counter and failure points:
 * fail_rd/fail_wr = n fails the n-th read/write (1-based; 0 never),
 * stick = 0 makes writes not take effect (read-back mismatch).
 */
struct fpmu { u32 reg; int nrd, nwr, fail_rd, fail_wr, stick_from, writes; };
static int frd(void *c, u32 *v)
{
	struct fpmu *p = c;

	if (++p->nrd == p->fail_rd)
		return -EIO;
	*v = p->reg;
	return 0;
}
static int fwr(void *c, u32 v)
{
	struct fpmu *p = c;

	if (++p->nwr == p->fail_wr)
		return -EIO;
	p->writes++;
	if (!p->stick_from || p->nwr < p->stick_from)
		p->reg = v;
	return 0;
}

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

/* exynos9810 ALIVE banks (pinctrl-exynos-arm64.c): name, eint_offset, pins */
static const struct { const char *n; u32 off; unsigned int pins; } bank[] = {
	{ "gpa0", 0x00, 8 }, { "gpa1", 0x04, 8 }, { "gpa2", 0x08, 8 },
	{ "gpa3", 0x0c, 8 }, { "gpa4", 0x10, 2 },
};

int main(void)
{
	unsigned int bit, i, p, seen = 0, n = 0;
	u32 m;

	/* the three wake sources named for S3 */
	CHECK(e9810_wake_bit(0x00, 1, &bit) && bit == 1, "PMIC gpa0-1 bit %u", bit);
	CHECK(e9810_wake_bit(0x04, 7, &bit) && bit == 15, "HOST_REQ gpa1-7 bit %u", bit);
	CHECK(e9810_wake_bit(0x08, 4, &bit) && bit == 20, "power key gpa2-4 bit %u", bit);
	/* gpa4 (SHUB_INT) has no bit, as 4.9's u32 mask */
	CHECK(!e9810_wake_bit(0x10, 0, &bit), "gpa4-0 must have no bit");
	CHECK(!e9810_wake_bit(0x10, 1, &bit), "gpa4-1 must have no bit");
	/* CMGP-style offsets far beyond: never a shift >= 32 */
	CHECK(!e9810_wake_bit(0x4c, 0, &bit), "gpm43 offset");
	CHECK(!e9810_wake_bit(0x00, 8, &bit), "pin 8 of an 8-pin bank");
	/* gpa0..gpa3 cover bits 0..31 exactly once */
	for (i = 0; i < 4; i++)
		for (p = 0; p < bank[i].pins; p++) {
			CHECK(e9810_wake_bit(bank[i].off, p, &bit), "%s-%u", bank[i].n, p);
			CHECK(!(seen & (1u << bit)), "bit %u twice", bit);
			seen |= 1u << bit;
			n++;
		}
	CHECK(seen == 0xffffffffu && n == 32, "coverage %#x %u", seen, n);

	/* mask: 1 = masked */
	m = 0xffffffffu;
	m = e9810_wake_mask_set(m, 15, true);
	CHECK(m == 0xffff7fffu, "HOST_REQ only %#x", m);
	m = e9810_wake_mask_set(m, 20, true);
	m = e9810_wake_mask_set(m, 1, true);
	CHECK(m == 0xffef7ffdu, "HOST_REQ+power key+PMIC %#x", m);
	m = e9810_wake_mask_set(m, 15, false);
	m = e9810_wake_mask_set(m, 1, false);
	/* the S1c r8 value: only the power key may wake */
	CHECK(m == 0xffefffffu, "power key only (S1c r8 0xffefffff) %#x", m);
	CHECK(e9810_wake_mask_set(m, 20, true) == m, "idempotent");

	/* filters: 4.9 exynos_eint_flt_config() */
	CHECK(e9810_fltcon_value(0, 0, 8, 0xc0) == 0xc0c0c0c0u, "8-pin FLTCON0 digital");
	CHECK(e9810_fltcon_value(0, 1, 8, 0xc0) == 0xc0c0c0c0u, "8-pin FLTCON1 digital");
	CHECK(e9810_fltcon_value(0xc0c0c0c0u, 1, 8, 0x80) == 0x80808080u, "8-pin FLTCON1 analog");
	/* gpa4: 2 pins, bytes 2..3 kept (4.9 loop_cnt = nr_pins) */
	CHECK(e9810_fltcon_value(0x11223344u, 0, 2, 0xc0) == 0x1122c0c0u, "gpa4 digital keeps 2..3");
	CHECK(e9810_fltcon_value(0x1122c0c0u, 0, 2, 0x80) == 0x11228080u, "gpa4 analog");
	/* S1c's power key byte: FLTCON1 (0x814) byte 0 = pin 4 */
	CHECK((e9810_fltcon_value(0, 1, 8, 0x80) & 0xff) == 0x80, "gpa2-4 analog byte");

	/* R1-S6: every refusal is decided before any write */
	CHECK(e9810_arm_refusal(true, 0x60c, 0x60c, false, false, true) == NULL, "arm");
	CHECK(e9810_arm_refusal(false, 0x60c, 0x60c, false, false, true) != NULL, "no prop");
	CHECK(e9810_arm_refusal(true, 0x604, 0x60c, false, false, true) != NULL, "bad offset");
	CHECK(e9810_arm_refusal(true, 0x60c, 0x60c, true, false, true) != NULL, "S1c armed");
	CHECK(e9810_arm_refusal(true, 0x60c, 0x60c, false, true, true) != NULL, "already armed");
	CHECK(e9810_arm_refusal(true, 0x60c, 0x60c, false, false, false) != NULL, "no PMU");
	CHECK(e9810_arm_refusal(true, 0x60c, 0x60c, true, true, false) != NULL, "all bad");

	/* R1-S2: install/restore over every failure point */
	{
		struct e9810_wake_state st;
		struct fpmu p;
		struct e9810_pmu_io io = { &p, frd, fwr };
		u32 rb;
		int r, f;

		/* normal sleep: install, resume restores */
		memset(&p, 0, sizeof(p)); memset(&st, 0, sizeof(st)); p.reg = 0;
		CHECK(e9810_wake_install(&io, &st, 0xffff7fffu, &rb) == 0 && p.reg == 0xffff7fffu && st.owned, "install");
		CHECK(e9810_wake_restore(&io, &st) && p.reg == 0 && !st.owned, "resume restore");
		CHECK(e9810_wake_restore(&io, &st) && p.writes == 2, "nothing owed: no write");

		/* first read fails: nothing written, nothing owed */
		memset(&p, 0, sizeof(p)); memset(&st, 0, sizeof(st)); p.reg = 0x5; p.fail_rd = 1;
		CHECK(e9810_wake_install(&io, &st, 0xffffffffu, &rb) != 0 && p.writes == 0 && !st.owned && p.reg == 0x5, "save read fails");

		/* write fails / read-back fails / mismatch: restored, not owed */
		for (f = 0; f < 3; f++) {
			memset(&p, 0, sizeof(p)); memset(&st, 0, sizeof(st)); p.reg = 0x5;
			if (f == 0) p.fail_wr = 1;
			if (f == 1) p.fail_rd = 2;	/* the read-back (the R1-S2 case) */
			if (f == 2) { p.stick_from = 1; p.reg = 0x5; }
			r = e9810_wake_install(&io, &st, 0xffff7fffu, &rb);
			if (f == 2)	/* never sticks: restore of 0x5 reads 0x5 back */
				CHECK(r == -EIO && !st.owned && p.reg == 0x5, "mismatch restored (f=%d)", f);
			else
				CHECK(r != 0 && !st.owned && p.reg == 0x5, "failure %d restored, reg %#x owned %d", f, p.reg, st.owned);
		}

		/* restore fails during the aborted install: still owed, first saved value kept */
		memset(&p, 0, sizeof(p)); memset(&st, 0, sizeof(st)); p.reg = 0x5;
		p.fail_rd = 2;	/* read-back of the install */
		p.fail_wr = 2;	/* the restore write */
		r = e9810_wake_install(&io, &st, 0xffff7fffu, &rb);
		CHECK(r != 0 && st.owned && st.saved == 0x5 && p.reg == 0xffff7fffu, "restore failed: still owed");
		/* the next install must not save the sleep mask as the original */
		r = e9810_wake_install(&io, &st, 0xffef7fffu, &rb);
		CHECK(r == 0 && st.saved == 0x5 && st.owned, "next install keeps the first saved value");
		CHECK(e9810_wake_restore(&io, &st) && p.reg == 0x5 && !st.owned, "owed restore done");

		/* resume restore read-back fails: ownership kept, retried later */
		memset(&p, 0, sizeof(p)); memset(&st, 0, sizeof(st)); p.reg = 0x7;
		CHECK(e9810_wake_install(&io, &st, 0xfffffffeu, &rb) == 0, "install 2");
		p.fail_rd = p.nrd + 1;	/* the restore's read-back */
		CHECK(!e9810_wake_restore(&io, &st) && st.owned, "restore not confirmed: still owed");
		CHECK(e9810_wake_restore(&io, &st) && !st.owned && p.reg == 0x7, "retry restores");
	}

	printf("e9810-eint-test: %d checks, %d failed\n", checks, fails);
	return fails != 0;
}
C
gcc -Wall -Werror -fsanitize=address,undefined -g -I"$t" -o "$t/t" "$t/t.c"
"$t/t"
