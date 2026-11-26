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
	CHECK(e9sw_budget_ok(E9SW_BUDGET_MIN_MS) && e9sw_budget_ok(15000) &&
	      e9sw_budget_ok(E9SW_BUDGET_MAX_MS), "budget in range");
	CHECK(!e9sw_budget_ok(E9SW_BUDGET_MAX_MS + 1) && !e9sw_budget_ok(~0U),
	      "budget high");
	/* the documented bounds: 2 s .. 120 s */
	CHECK(!e9sw_budget_ok(1999) && e9sw_budget_ok(2000), "budget 2 s bound");
	CHECK(e9sw_budget_ok(120000) && !e9sw_budget_ok(120001),
	      "budget 120 s bound");
}

/*
 * The trial DT budget: valid, and the watch must fire before the soft
 * lockup panic of a CPU that stopped scheduling during the cycle. That
 * report comes 20-24 s (2 * watchdog_thresh, checked every 4 s) after the
 * CPU's last schedule, which is at least 0 s after dpm_prepare: the budget
 * must stay below 20 s, with 2 s to spare for the 300 ms report stage.
 */
static void test_trial_budget(unsigned long dt_ms)
{
	CHECK(e9sw_budget_ok(dt_ms), "trial budget %lu ms invalid", dt_ms);
	CHECK(dt_ms + 2000 <= 20000, "trial budget %lu ms does not beat the soft lockup panic",
	      dt_ms);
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

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s <trial budget ms> [suspend_resume actions...]\n",
			argv[0]);
		return 2;
	}
	test_trial_budget(strtoul(argv[1], NULL, 0));
	test_phases(argc - 1, argv + 1);
	test_lines();
	test_budget();
	test_top();
	test_misc();
	printf("e9810-sleep-watch-test: %u checks, %u failures\n", checks,
	       failures);
	return failures ? 1 : 0;
}
