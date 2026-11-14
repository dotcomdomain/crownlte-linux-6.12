#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Interleaving model of ssp_enable() and the SHUB_INT IRQ depth
# (crownlte sensors S3, Documentation/crownlte/sensors-s3.md 2.1).
# 4.9/S2 ssp_enable(): unlocked "if (enable == !bSspShutdown) return;",
# then enable_irq()/disable_irq(), then the flag. Callers race (MCU-ready
# work under comm_mutex, lhd's ESW:NOTREADY control write, the enable_irq
# store under ssp_enable_mutex). S3: the check, the IRQ change (tracked by
# shub_int_on) and the flag in one ssp_state_lock section.
# Violation at the end: IRQ depth < 0 (unbalanced enable), > 1, or IRQ
# enabled != SSP enabled. The S3 protocol must have 0; the old one must not.
set -eu
t=$(mktemp -d)
trap "rm -rf $t" EXIT
cat > "$t/m.c" <<'C'
#include <stdio.h>
#include <string.h>

/* shared state */
struct st { int shutdown; int depth; int on; };
/* per caller: target value and program counter */
struct pr { int en; int pc; int skip; };

static int nproc, s3, bad, total, exit_code;

/* old: pc0 check, pc1 irq change, pc2 flag; S3: one atomic step */
static int step(struct st *s, struct pr *p)
{
	if (s3) {
		if (p->en != !s->shutdown) {
			if (p->en != s->on) {
				s->on = p->en;
				s->depth += p->en ? -1 : 1;
			}
			s->shutdown = !p->en;
		}
		p->pc = 3;
		return 1;
	}
	switch (p->pc) {
	case 0:
		p->skip = (p->en == !s->shutdown);
		p->pc = p->skip ? 3 : 1;
		return 1;
	case 1:
		s->depth += p->en ? -1 : 1;	/* enable_irq / disable_irq */
		p->pc = 2;
		return 1;
	case 2:
		s->shutdown = !p->en;
		p->pc = 3;
		return 1;
	}
	return 0;
}

static void run(struct st s, struct pr *p)
{
	int i, any = 0;

	for (i = 0; i < nproc; i++) {
		if (p[i].pc < 3) {
			struct st s2 = s;
			struct pr q[4];

			memcpy(q, p, sizeof(q));
			step(&s2, &q[i]);
			run(s2, q);
			any = 1;
		}
	}
	if (any)
		return;
	total++;
	{
		int irq_on = s.depth == 0;

		if (s.depth < 0 || s.depth > 1 || irq_on != !s.shutdown)
			bad++;
	}
}

static void scen(const char *name, int start_on, const int *en, int n,
		 int old_must_fail)
{
	struct st s = { !start_on, start_on ? 0 : 1, start_on };
	struct pr p[4] = { 0 };
	int i, oldbad, s3bad, oldtot, s3tot;

	nproc = n;
	for (i = 0; i < n; i++)
		p[i].en = en[i];
	s3 = 0; bad = total = 0; run(s, p); oldbad = bad; oldtot = total;
	s3 = 1; bad = total = 0; run(s, p); s3bad = bad; s3tot = total;
	i = s3bad == 0 && (!old_must_fail || oldbad > 0);
	printf("%s %s: S3 %d interleavings, %d bad; 4.9/S2 %d of %d bad%s\n",
	       i ? "PASS" : "FAIL", name, s3tot, s3bad, oldbad, oldtot,
	       old_must_fail ? " (must be > 0)" : "");
	if (!i)
		exit_code = 1;
}

int main(void)
{
	static const int on_on[] = { 1, 1 }, off_off[] = { 0, 0 },
			 on_off[] = { 1, 0 }, on_off_on[] = { 1, 0, 1 };

	scen("two enables from off (MCU-ready vs MCU-ready)", 0, on_on, 2, 1);
	scen("two disables from on (session end vs enable_irq=0)", 1, off_off, 2, 1);
	scen("enable vs disable from off", 0, on_off, 2, 0);
	scen("enable, disable, enable from on", 1, on_off_on, 3, 1);
	return exit_code;
}
C
gcc -Wall -Werror -fsanitize=address,undefined -g -o "$t/m" "$t/m.c"
"$t/m"
