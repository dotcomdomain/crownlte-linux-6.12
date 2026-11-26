// SPDX-License-Identifier: GPL-2.0
/*
 * Host test of the pure parts of the crownlte trial sleep watch
 * (include/soc/samsung/exynos9810-sleep-watch.h, the block between the
 * e9810-sleep-watch-pure markers; Documentation/crownlte/sleep-1.md
 * section 19). Built by e9810-sleep-watch-test.sh with -Wall -Wextra
 * -Werror. Arguments: the trial DT cycle budget (ms), then the actions the
 * PM core passes to trace_suspend_resume (extracted from the tree): every
 * dpm_* action must be a phase with exactly one start and one end site,
 * every other action must be ignored.
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pure.h"

static unsigned int checks, failures;

#define CHECK(cond, ...) do {						\
	checks++;							\
	if (!(cond)) {							\
		failures++;						\
		fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);	\
		fprintf(stderr, __VA_ARGS__);				\
		fputc('\n', stderr);					\
	}								\
} while (0)

/* Actions the watch must ignore (fired with interrupts off, or not ours). */
static const char * const ignored[] = {
	"machine_suspend", "CPU_OFF", "CPU_ON", "freeze_processes",
	"thaw_processes", "suspend_enter", "sync_filesystems",
	"resume_console", "dpm_resume_user", "", "dpm_", "dpm_resume_noirq ",
	"DPM_PREPARE", "dpm_suspend_late_x",
};

static void test_phases(int argc, char **argv)
{
	int p, i, seen[E9SW_NR_PH] = { 0 };

	CHECK(e9sw_phase_of(NULL) == E9SW_PH_NONE, "NULL action");
	for (p = E9SW_PH_PREPARE; p < E9SW_NR_PH; p++) {
		const char *a = e9sw_phase_action((enum e9sw_phase)p);

		CHECK(a && (int)e9sw_phase_of(a) == p, "round trip %d", p);
		CHECK(strcmp(e9sw_phase_name((enum e9sw_phase)p), "-"),
		      "name %d", p);
		CHECK(e9sw_phase_back((enum e9sw_phase)p) ==
		      (p >= E9SW_PH_RESUME_NOIRQ), "back %d", p);
	}
	CHECK(!e9sw_phase_action(E9SW_PH_NONE), "no action for NONE");
	CHECK(!e9sw_phase_action(E9SW_NR_PH), "no action past the end");
	CHECK(!strcmp(e9sw_phase_name(E9SW_PH_NONE), "-"), "NONE name");
	CHECK(!e9sw_phase_back(E9SW_PH_NONE) && !e9sw_phase_back(E9SW_NR_PH),
	      "back bounds");
	for (i = 0; i < (int)(sizeof(ignored) / sizeof(ignored[0])); i++)
		CHECK(e9sw_phase_of(ignored[i]) == E9SW_PH_NONE, "ignored '%s'",
		      ignored[i]);

	/* every dpm_* action in the tree is a phase, every phase is in it */
	for (i = 1; i < argc; i++) {
		enum e9sw_phase ph = e9sw_phase_of(argv[i]);

		if (!strncmp(argv[i], "dpm_", 4)) {
			CHECK(ph != E9SW_PH_NONE, "tree action %s unknown",
			      argv[i]);
			seen[ph]++;
		} else {
			CHECK(ph == E9SW_PH_NONE, "tree action %s taken",
			      argv[i]);
		}
	}
	if (argc > 1)
		for (p = E9SW_PH_PREPARE; p < E9SW_NR_PH; p++)
			CHECK(seen[p] == 2, "phase %s: %d tracepoints in the tree, want start+end",
			      e9sw_phase_name((enum e9sw_phase)p), seen[p]);
}

static void test_lines(void)
{
	unsigned long long dts[] = { 0, 1, E9SW_SLOW_NS - 1, E9SW_SLOW_NS,
				     E9SW_SLOW_NS + 1, 1000000000ULL };
	int p, d, e, deep;
	unsigned int printed;

	for (deep = 0; deep < 2; deep++)
		for (p = E9SW_PH_NONE; p < E9SW_NR_PH; p++)
			for (d = 0; d < 6; d++)
				for (e = 0; e < 2; e++)
					for (printed = 0; printed < E9SW_SLOW_LINES + 3; printed++) {
						enum e9sw_line l = e9sw_cb_line(deep, (enum e9sw_phase)p,
								dts[d], e ? -5 : 0, printed);
						bool want = deep && p >= E9SW_PH_RESUME_NOIRQ &&
							    (dts[d] >= E9SW_SLOW_NS || e);
						enum e9sw_line w = !want ? E9SW_LINE_NONE :
							printed < E9SW_SLOW_LINES ? E9SW_LINE_PRINT :
							E9SW_LINE_DROP;

						CHECK(l == w, "line deep %d phase %d dt %llu err %d printed %u: %d want %d",
						      deep, p, dts[d], e, printed, l, w);
					}

	/* one cycle: never more than E9SW_SLOW_LINES printed, the rest counted */
	printed = 0;
	{
		unsigned int dropped = 0, i;

		for (i = 0; i < 100; i++) {
			enum e9sw_line l = e9sw_cb_line(true, E9SW_PH_RESUME,
							5000000ULL, 0, printed);

			if (l == E9SW_LINE_PRINT)
				printed++;
			else if (l == E9SW_LINE_DROP)
				dropped++;
		}
		CHECK(printed == E9SW_SLOW_LINES && dropped == 100 - E9SW_SLOW_LINES,
		      "cycle budget %u/%u", printed, dropped);
	}
}

static void test_budget(void)
{
	CHECK(!e9sw_budget_ok(0) && !e9sw_budget_ok(E9SW_BUDGET_MIN_MS - 1),
	      "budget low");
	CHECK(e9sw_budget_ok(E9SW_BUDGET_MIN_MS) && e9sw_budget_ok(60000) &&
	      e9sw_budget_ok(E9SW_BUDGET_MAX_MS), "budget in range");
	CHECK(!e9sw_budget_ok(E9SW_BUDGET_MAX_MS + 1) && !e9sw_budget_ok(~0U),
	      "budget high");
	/* the documented bounds: 2 s .. 90 s (half the 180 s cap) */
	CHECK(!e9sw_budget_ok(1999) && e9sw_budget_ok(2000), "budget 2 s bound");
	CHECK(e9sw_budget_ok(90000) && !e9sw_budget_ok(90001),
	      "budget 90 s bound");
	CHECK(E9SW_CAP_MS == 180000 && E9SW_BUDGET_MAX_MS * 2 == E9SW_CAP_MS,
	      "cap 180 s");
}

/*
 * The trial DT budget (fix round 3): the watch need not beat the soft
 * lockup panic (a CPU that stops scheduling, the r17 GIC livelock, panics
 * at 20-24 s and the panic notifier gives it the CL0 final stop). It must
 * leave a slow but recoverable callback alone: UFS resume's START STOP UNIT,
 * 10 s per attempt, 3 attempts (ufshcd_execute_start_stop(): allowed 2
 * retries), 30 s inside one callback with no PM event: at least twice that.
 * And a wide margin over the healthy cycles seen (r15-r17: at most 355 ms
 * awake from "PM: suspend entry" to "PM: suspend exit").
 */
#define E9SW_HEALTHY_CYCLE_MS	355
#define E9SW_UFS_SSU_MS		(3 * 10000)
static void test_trial_budget(unsigned long dt_ms)
{
	CHECK(e9sw_budget_ok(dt_ms), "trial budget %lu ms invalid", dt_ms);
	CHECK(dt_ms >= 2 * E9SW_UFS_SSU_MS,
	      "trial budget %lu ms under twice a UFS START STOP retry run", dt_ms);
	CHECK(dt_ms >= 40 * E9SW_HEALTHY_CYCLE_MS,
	      "trial budget %lu ms under 40x the slowest healthy cycle", dt_ms);
	CHECK(2 * dt_ms <= E9SW_CAP_MS,
	      "trial budget %lu ms: the cap leaves no second budget", dt_ms);
}

/* ---- fix2 item 1: when a cycle counts as stuck -------------------------- */

#define MS 1000000ULL
#define STAGE2 (300 * MS)

enum { EV_P, EV_SLEEP, EV_WAKE };

struct ev {
	unsigned long long t;		/* CLOCK_MONOTONIC ns since dpm_prepare */
	int kind;
};

/*
 * The driver's state machine over CLOCK_MONOTONIC (e9sw_fire(),
 * e9sw_s2idle(), the progress probes), stage 1 taking no time. Returns the
 * monotonic time stage 2 acts at, or 0 if it never does before @horizon.
 */
static unsigned long long simulate(const struct ev *ev, int n,
				   unsigned long long budget,
				   unsigned long long horizon,
				   unsigned int *reports, unsigned int *withdrawn)
{
	unsigned long long cap = (unsigned long long)E9SW_CAP_MS * MS;
	unsigned long long timer = budget, now, next = 0;
	unsigned int seq = 0, rseq = 0;
	int stage = 0, i = 0, armed_timer = 1;
	bool overlong = false;
	struct e9sw_clock c;
	enum e9sw_verdict v;

	*reports = *withdrawn = 0;
	e9sw_clk_start(&c, 0);
	for (;;) {
		unsigned long long tev = i < n ? ev[i].t : horizon;

		if (armed_timer && timer <= tev) {
			now = timer;
			armed_timer = 0;
			if (now > horizon)
				return 0;
			if (stage == 0) {
				v = e9sw_verdict(&c, now, budget, cap, &next);
				if (v == E9SW_WAIT) {
					timer = now + next;
					armed_timer = 1;
					continue;
				}
				stage = 1;
				overlong = v == E9SW_OVERLONG;
				rseq = seq;
				(*reports)++;
				timer = now + STAGE2;
				armed_timer = 1;
				continue;
			}
			if (e9sw_still_stuck(rseq, seq, overlong))
				return now;
			stage = 0;
			(*withdrawn)++;
			v = e9sw_verdict(&c, now, budget, cap, &next);
			timer = now + (v == E9SW_WAIT ? next : 0);
			armed_timer = 1;
			continue;
		}
		if (i >= n)
			return 0;
		now = ev[i].t;
		switch (ev[i].kind) {
		case EV_P:
			seq++;
			e9sw_clk_progress(&c, now);
			break;
		case EV_SLEEP:
			e9sw_clk_sleep(&c, now);
			armed_timer = 0;
			break;
		case EV_WAKE:
			e9sw_clk_wake(&c, now);
			seq++;
			stage = 0;
			if (e9sw_verdict(&c, now, budget, cap, &next) != E9SW_WAIT)
				next = 0;
			timer = now + next;
			armed_timer = 1;
			break;
		}
		i++;
	}
}

static int add(struct ev *e, int n, unsigned long long t, int kind)
{
	e[n].t = t;
	e[n].kind = kind;
	return n + 1;
}

static void test_stall_rules(unsigned long dt_ms)
{
	unsigned long long b = (unsigned long long)dt_ms * MS, t, act;
	static struct ev e[4096];
	unsigned int rep, wd;
	int n, k;

	/* A: healthy s2idle cycle waiting 45 s for its wake alarm while a CPU
	 *    fell back to ordinary idle (CLOCK_MONOTONIC runs on) */
	n = 0;
	for (t = 0; t <= 200 * MS; t += 20 * MS)
		n = add(e, n, t, EV_P);
	n = add(e, n, 210 * MS, EV_SLEEP);
	n = add(e, n, 45210 * MS, EV_WAKE);
	for (t = 45220 * MS; t <= 45400 * MS; t += 20 * MS)
		n = add(e, n, t, EV_P);
	act = simulate(e, n, b, 50000 * MS, &rep, &wd);
	CHECK(!act && !rep, "A: healthy 45 s s2idle wait tripped the watch at %llu ms",
	      act / MS);

	/* B: healthy slow cycle: 60 callbacks of 400 ms each (24 s awake) */
	n = 0;
	for (k = 0; k <= 60; k++)
		n = add(e, n, (unsigned long long)k * 400 * MS, EV_P);
	act = simulate(e, n, b, 24500 * MS, &rep, &wd);
	CHECK(!act && !rep, "B: slow but progressing cycle tripped at %llu ms",
	      act / MS);

	/* C: one callback hangs from 300 ms on: acts budget + 300 ms later */
	n = 0;
	n = add(e, n, 0, EV_P);
	n = add(e, n, 300 * MS, EV_P);
	act = simulate(e, n, b, b + 60000 * MS, &rep, &wd);
	CHECK(act == 300 * MS + b + STAGE2 && rep == 1,
	      "C: stuck callback acted at %llu ms (reports %u)", act / MS, rep);

	/* D: r17: deep resume_noirq at 250 ms, then nothing runs */
	n = 0;
	for (t = 0; t <= 250 * MS; t += 10 * MS)
		n = add(e, n, t, EV_P);
	act = simulate(e, n, b, b + 60000 * MS, &rep, &wd);
	CHECK(act == 250 * MS + b + STAGE2, "D: r17 stall acted at %llu ms",
	      act / MS);

	/* J: fix3: UFS resume retries START STOP UNIT 3 x 10 s inside one
	 *    callback, twice in a row (two LUN/device callbacks), then goes on */
	n = 0;
	n = add(e, n, 0, EV_P);
	n = add(e, n, 100 * MS, EV_P);
	n = add(e, n, 30100 * MS, EV_P);
	n = add(e, n, 60100 * MS, EV_P);
	for (t = 60200 * MS; t <= 60400 * MS; t += 20 * MS)
		n = add(e, n, t, EV_P);
	act = simulate(e, n, b, 61000 * MS, &rep, &wd);
	CHECK(!act && !rep, "J: UFS START STOP retries tripped the watch at %llu ms",
	      act / MS);

	/* K: one callback just under the budget, then the cycle ends */
	n = 0;
	n = add(e, n, 0, EV_P);
	n = add(e, n, b - 1000 * MS, EV_P);
	n = add(e, n, b - 900 * MS, EV_P);
	act = simulate(e, n, b, b - 800 * MS, &rep, &wd);
	CHECK(!act && !rep, "K: callback of budget - 1 s acted at %llu ms", act / MS);

	/* L: UFS host reset retries (5 x 20 s) that complete callbacks in
	 *    between: progress, well under the cap */
	n = 0;
	for (k = 0; k <= 5; k++)
		n = add(e, n, (unsigned long long)k * 20000 * MS, EV_P);
	n = add(e, n, 100100 * MS, EV_P);
	act = simulate(e, n, b, 100200 * MS, &rep, &wd);
	CHECK(!act && !rep, "L: progressing UFS host resets acted at %llu ms",
	      act / MS);

	/* E: progress between the report and stage 2: withdrawn, no act */
	n = 0;
	n = add(e, n, 100 * MS, EV_P);
	n = add(e, n, 100 * MS + b + 150 * MS, EV_P);
	n = add(e, n, 100 * MS + b + 200 * MS, EV_P);
	act = simulate(e, n, b, 100 * MS + b + 5000 * MS, &rep, &wd);
	CHECK(!act && rep == 1 && wd == 1, "E: act %llu ms, reports %u withdrawn %u",
	      act / MS, rep, wd);

	/* F: a livelock that keeps completing callbacks: the 180 s cap */
	n = 0;
	for (k = 0; k < 200; k++)
		n = add(e, n, (unsigned long long)k * 1000 * MS, EV_P);
	act = simulate(e, n, b, 200000 * MS, &rep, &wd);
	CHECK(act == (unsigned long long)E9SW_CAP_MS * MS + STAGE2,
	      "F: livelock acted at %llu ms", act / MS);

	/* G: ten minutes asleep never count; stuck after the wake */
	n = 0;
	n = add(e, n, 0, EV_P);
	n = add(e, n, 1000 * MS, EV_SLEEP);
	n = add(e, n, 601000 * MS, EV_WAKE);
	act = simulate(e, n, b, 700000 * MS, &rep, &wd);
	CHECK(act == 601000 * MS + b + STAGE2, "G: acted at %llu ms", act / MS);

	/* H: the report, then the cycle reaches s2idle before stage 2 */
	n = 0;
	n = add(e, n, 0, EV_P);
	n = add(e, n, b + 100 * MS, EV_SLEEP);
	n = add(e, n, b + 30000 * MS, EV_WAKE);
	n = add(e, n, b + 30100 * MS, EV_P);
	act = simulate(e, n, b, b + 30200 * MS, &rep, &wd);
	CHECK(!act && rep == 1, "H: acted at %llu ms after a report and s2idle",
	      act / MS);

	/* I: s2idle wake stuck right after: counted from the wake */
	n = 0;
	n = add(e, n, 0, EV_P);
	n = add(e, n, 5000 * MS, EV_SLEEP);
	n = add(e, n, 20000 * MS, EV_WAKE);
	act = simulate(e, n, b, b + 60000 * MS, &rep, &wd);
	CHECK(act == 20000 * MS + b + STAGE2, "I: acted at %llu ms", act / MS);
}

/* e9sw_verdict() against a reference on random clocks. */
static void test_verdict(void)
{
	unsigned long long cap = (unsigned long long)E9SW_CAP_MS * MS;
	unsigned int round;

	srand(777);
	for (round = 0; round < 200000; round++) {
		struct e9sw_clock c;
		unsigned long long now, budget, next = 0, a, q, n2 = 0;
		enum e9sw_verdict v, w;

		c.awake_ns = (unsigned long long)(rand() % 220000) * MS;
		c.seg_t0 = (unsigned long long)(rand() % 100000) * MS;
		c.asleep = rand() & 1;
		now = c.seg_t0 + (unsigned long long)(rand() % 100000) * MS;
		if (rand() % 8 == 0)
			now = c.seg_t0 ? c.seg_t0 - 1 : 0;	/* clock behind */
		budget = (unsigned long long)(E9SW_BUDGET_MIN_MS +
				rand() % (E9SW_BUDGET_MAX_MS - E9SW_BUDGET_MIN_MS + 1)) * MS;
		a = e9sw_awake(&c, now);
		c.quiet_ns = rand() % 4 ? (unsigned long long)rand() % (a + 1) :
			     a + 5 * MS;		/* stale, ahead */
		q = c.quiet_ns;
		v = e9sw_verdict(&c, now, budget, cap, &next);
		CHECK(a == (c.asleep || now < c.seg_t0 ? c.awake_ns :
			    c.awake_ns + now - c.seg_t0), "awake");
		if (a >= cap)
			CHECK(v == E9SW_OVERLONG, "cap not reported");
		else if (q <= a && a - q >= budget)
			CHECK(v == E9SW_STALL, "stall not reported");
		else {
			CHECK(v == E9SW_WAIT && next > 0 && a + next <= cap &&
			      a + next <= q + budget &&
			      (a + next == cap || a + next == q + budget),
			      "wait %llu", next);
			/* no progress for @next more: no longer WAIT */
			if (!c.asleep && now >= c.seg_t0) {
				w = e9sw_verdict(&c, now + next, budget, cap, &n2);
				CHECK(w != E9SW_WAIT, "still WAIT at the due time");
			}
		}
	}
	/* asleep: the awake time stands still */
	{
		struct e9sw_clock c;

		e9sw_clk_start(&c, 1000);
		e9sw_clk_sleep(&c, 3000);
		CHECK(e9sw_awake(&c, 1000000000ULL) == 2000, "asleep counts");
		e9sw_clk_sleep(&c, 5000);
		CHECK(e9sw_awake(&c, 9000) == 2000, "double sleep");
		e9sw_clk_wake(&c, 10000);
		CHECK(e9sw_awake(&c, 10500) == 2500 && c.quiet_ns == 2000,
		      "wake: awake %llu quiet %llu", e9sw_awake(&c, 10500),
		      c.quiet_ns);
		e9sw_clk_wake(&c, 11000);
		CHECK(e9sw_awake(&c, 11000) == 3000 && c.quiet_ns == 3000,
		      "wake while awake is progress only");
	}
}

/* fix2 items 1 and 5: confirmation and the exact-panic binding. */
static void test_panic_binding(void)
{
	static const char own[] =
		"sleep watch: deep cycle 3 stuck in resume_noirq (TRIAL ONLY, 0123456789abcdef)";
	char trunc[sizeof(own)];

	CHECK(e9sw_still_stuck(5, 5, false), "no progress: act");
	CHECK(!e9sw_still_stuck(5, 6, false), "progress: withdraw");
	CHECK(e9sw_still_stuck(5, 9, true), "cap: act despite progress");

	CHECK(e9sw_panic_binds(3, 2, own, own), "own panic on its CPU");
	CHECK(!e9sw_panic_binds(3, 1, own, own), "own message on another CPU");
	CHECK(!e9sw_panic_binds(0, 2, own, own), "no pending panic");
	CHECK(!e9sw_panic_binds(3, 2, "Asynchronous SError Interrupt", own),
	      "SError on the watch's CPU after the marker");
	CHECK(!e9sw_panic_binds(3, 2, "softlockup: hung tasks", own),
	      "soft lockup panic");
	CHECK(!e9sw_panic_binds(3, 2, NULL, own), "no message");
	CHECK(!e9sw_panic_binds(3, 2, "", ""), "empty own message");
	CHECK(!e9sw_panic_binds(3, 2, own, NULL), "no own message");
	memcpy(trunc, own, sizeof(own));
	trunc[sizeof(own) - 3] = '\0';
	CHECK(!e9sw_panic_binds(3, 2, trunc, own), "truncated message");
	memcpy(trunc, own, sizeof(own));
	trunc[sizeof(own) - 2] ^= 1;		/* another token */
	CHECK(!e9sw_panic_binds(3, 2, trunc, own), "another token");

	CHECK(e9sw_sleep_action("machine_suspend"), "machine_suspend");
	CHECK(!e9sw_sleep_action(NULL) && !e9sw_sleep_action("machine_suspen") &&
	      !e9sw_sleep_action("machine_suspend ") &&
	      !e9sw_sleep_action("dpm_suspend"), "other actions");
	CHECK(e9sw_phase_of("machine_suspend") == E9SW_PH_NONE,
	      "machine_suspend is no device phase");
}

/* Reference: stable sort of (count desc), keep first n with count > 0. */
static void ref_top(const unsigned int *cnt, int nirq, struct e9sw_top *t,
		    unsigned int n)
{
	unsigned int k = 0;
	int i;

	e9sw_top_init(t, n);
	while (k < n) {
		int best = -1;

		for (i = 0; i < nirq; i++) {
			unsigned int j;
			bool used = false;

			if (!cnt[i])
				continue;
			for (j = 0; j < k; j++)
				used |= t[j].irq == i;
			if (used)
				continue;
			if (best < 0 || cnt[i] > cnt[best])
				best = i;
		}
		if (best < 0)
			break;
		t[k].irq = best;
		t[k].count = cnt[best];
		k++;
	}
}

static void test_top(void)
{
	struct e9sw_top t[5], r[5];
	unsigned int cnt[64], n, round;
	int i;

	srand(12345);
	for (round = 0; round < 20000; round++) {
		int nirq = 1 + rand() % 64;

		n = 1 + rand() % 5;
		for (i = 0; i < nirq; i++)
			cnt[i] = (rand() % 4) ? (unsigned int)(rand() % 8) :
				 (unsigned int)rand();
		e9sw_top_init(t, n);
		for (i = 0; i < nirq; i++)
			e9sw_top_add(t, n, i, cnt[i]);
		ref_top(cnt, nirq, r, n);
		for (i = 0; i < (int)n; i++)
			CHECK(t[i].irq == r[i].irq && t[i].count == r[i].count,
			      "round %u slot %d: %d/%u want %d/%u", round, i,
			      t[i].irq, t[i].count, r[i].irq, r[i].count);
	}
	/* zero never enters; unused slots stay -1 */
	e9sw_top_init(t, 3);
	e9sw_top_add(t, 3, 7, 0);
	CHECK(t[0].irq == -1 && t[0].count == 0, "zero count entered");
	e9sw_top_add(t, 3, 9, 4);
	CHECK(t[0].irq == 9 && t[1].irq == -1 && t[2].irq == -1, "one entry");
}

static void test_misc(void)
{
	CHECK(e9sw_delta(10, 3) == 7, "delta");
	CHECK(e9sw_delta(2, 0xfffffffeU) == 4, "delta wraps");
	CHECK(e9sw_delta(5, 5) == 0, "delta zero");

	CHECK(e9sw_gic_lines(0) == 32, "typer 0");
	CHECK(e9sw_gic_lines(0x7) == 256, "typer 7");
	CHECK(e9sw_gic_lines(0x0f) == 512, "typer 15");
	CHECK(e9sw_gic_lines(0x1f) == 1020, "typer 31 capped");
	CHECK(e9sw_gic_lines(0xffffffe7) == 256, "typer upper bits ignored");

	CHECK(e9sw_gic_bits(0x0f, 0x3c, 0x80, false) == 0x0c, "pending&enabled");
	CHECK(e9sw_gic_bits(0x0f, 0x3c, 0x80, true) == 0x80, "active");
	CHECK(e9sw_gic_bits(0, ~0U, 0, false) == 0, "disabled pending hidden");
}

/*
 * fix4: the soft lockup panic's binding, the CL0 window's count against
 * the trial budget and the block's longest count, the progress pet rate.
 */
static void test_fix4(unsigned long budget_ms)
{
	static const char own[] =
		"sleep watch: s2idle cycle 2 stuck in suspend (TRIAL ONLY, 0123456789abcdef)";
	static const char * const not_sl[] = {
		"softlockup: hung task", "softlockup: hung tasks ",
		"Softlockup: hung tasks", "softlockup: hung tasks\n", "",
		"hardlockup: hung tasks", "Fatal exception in interrupt",
		"Asynchronous SError Interrupt",
	};
	/* CL0: 26 MHz / 128 / 256, 0xffff (s3c2410wdt_max_timeout()) */
	const int block_max_s = (int)((0xffffULL * 256 * 128) / 26000000ULL);
	int hold_s;
	unsigned int i;

	CHECK(!strcmp(E9SW_SOFTLOCKUP_MSG, "softlockup: hung tasks"), "message");
	CHECK(e9sw_panic_kind(3, 2, own, own, true, true, true) == E9SW_PANIC_OWN,
	      "own panic");
	CHECK(e9sw_panic_kind(3, 2, own, own, false, false, false) == E9SW_PANIC_OWN,
	      "own panic, any context");
	CHECK(e9sw_panic_kind(0, 2, E9SW_SOFTLOCKUP_MSG, own, true, true, true) ==
	      E9SW_PANIC_SOFTLOCKUP, "soft lockup in a cycle");
	CHECK(e9sw_panic_kind(1, 0, E9SW_SOFTLOCKUP_MSG, own, true, true, true) ==
	      E9SW_PANIC_SOFTLOCKUP, "soft lockup on the CPU the watch marked");
	CHECK(e9sw_panic_kind(0, 2, E9SW_SOFTLOCKUP_MSG, own, false, true, true) ==
	      E9SW_PANIC_OTHER, "soft lockup outside a cycle");
	CHECK(e9sw_panic_kind(0, 2, E9SW_SOFTLOCKUP_MSG, own, true, false, true) ==
	      E9SW_PANIC_OTHER, "that message outside hard interrupt context");
	CHECK(e9sw_panic_kind(0, 2, E9SW_SOFTLOCKUP_MSG, own, true, true, false) ==
	      E9SW_PANIC_OTHER, "that message without TAINT_SOFTLOCKUP");
	CHECK(e9sw_panic_kind(0, 2, NULL, own, true, true, true) == E9SW_PANIC_OTHER,
	      "no message");
	for (i = 0; i < sizeof(not_sl) / sizeof(not_sl[0]); i++)
		CHECK(e9sw_panic_kind(0, 2, not_sl[i], own, true, true, true) ==
		      E9SW_PANIC_OTHER, "'%s' bound", not_sl[i]);

	CHECK(e9sw_hold_timeout_s(60000) == 80, "60 s budget: 80 s window");
	CHECK(e9sw_hold_timeout_s(60001) == 81, "rounded up");
	CHECK(e9sw_hold_ok(65, 60000) && !e9sw_hold_ok(64, 60000), "5 s margin");
	CHECK(!e9sw_hold_ok(0, 2000) && !e9sw_hold_ok(-19, 2000), "no count");
	CHECK(block_max_s == 82, "block max %d s", block_max_s);
	/* the trial budget: the window the driver can load outlasts it */
	hold_s = (int)e9sw_hold_timeout_s(budget_ms);
	if (hold_s > block_max_s)
		hold_s = block_max_s;
	CHECK(e9sw_hold_ok(hold_s, budget_ms),
	      "trial budget %lu ms: CL0 window %d s too short", budget_ms, hold_s);
	CHECK(!e9sw_hold_ok(block_max_s, E9SW_BUDGET_MAX_MS),
	      "the largest budget cannot be covered (probe warns)");

	CHECK(e9sw_pet_due(1000000000ULL, 0), "1 s: due");
	CHECK(!e9sw_pet_due(999999999ULL, 0), "under 1 s: not due");
	CHECK(e9sw_pet_due(3000000000ULL, 2000000000ULL), "1 s later");
	CHECK(!e9sw_pet_due(5, 10), "earlier stamp: not due");
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s <trial budget ms> [suspend_resume actions...]\n",
			argv[0]);
		return 2;
	}
	test_trial_budget(strtoul(argv[1], NULL, 0));
	test_stall_rules(strtoul(argv[1], NULL, 0));
	test_verdict();
	test_panic_binding();
	test_fix4(strtoul(argv[1], NULL, 0));
	test_phases(argc - 1, argv + 1);
	test_lines();
	test_budget();
	test_top();
	test_misc();
	printf("e9810-sleep-watch-test: %u checks, %u failures\n", checks,
	       failures);
	return failures ? 1 : 0;
}
