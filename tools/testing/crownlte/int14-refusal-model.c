// SPDX-License-Identifier: GPL-2.0
/*
 * integration-14: hw-6 touch low power and sleep-3 display power refuse
 * system suspends with their own bounded counters (N = 2 each, then a
 * fallback). This host model runs both decisions together, with their real
 * helpers (exynos9810-touch-lp-model.h e9810_tlp_suspend_decide(),
 * exynos9810-display-model.h e9810_dp_suspend_abort() / e9810_dp_fallback()),
 * the driver bookkeeping around them (sec_ts_pm_suspend(), dp_suspend()) and
 * the sleep arbiter's choice (deep, or s2idle when vetoed: the display's
 * display-domain-on veto in its fallback, or another veto such as a USB
 * host). The device suspend order is either: the first refuser aborts the
 * attempt and the other is not asked.
 *
 * For every combination of: order (touch first / display first), touch
 * fault (none, broken: low power never established, flapping, random),
 * display fault (none, domain stuck on), forced s2idle (no / yes), and
 * 2000 random seeds for the random patterns, within one screen-off:
 *  - at most 4 refused suspends in a row (2 + 2) and a suspend by the 5th
 *    attempt, for every touch pattern, flapping included, with deep or s2idle
 *    requested (int14 r1, Sol R1-S1: an attempt touch accepts no longer
 *    refills its budget; r0 gave 8 with a flapping IC: 2 + 1 + 2 + 1 + 2);
 *  - touch and display each refuse at most 2 per screen-off;
 *  - in the display fallback a deep attempt never happens (vetoed) and
 *    an s2idle goes ahead with the domain on.
 * Mutations (each must FAIL): touch never falls back; display never falls
 * back; the display fallback does not veto deep; r0's refill of the touch
 * budget on an accepted attempt (int14 r1). int14-refusal-model.sh also
 * builds this model and touch-lp-model-test against a header with that
 * refill restored, and both must fail.
 *
 * Documentation/crownlte/integration-14.md section 3.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "exynos9810-display-model.h"
#include "exynos9810-touch-lp-model.h"

static int mut_touch_nofb, mut_disp_nofb, mut_noveto, mut_old_reset;
static unsigned long checks, fails;

#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; \
	if (fails < 20 && !mut_touch_nofb && !mut_disp_nofb && !mut_noveto && !mut_old_reset) { \
	printf("FAIL %s:%d: ", __func__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)

enum { T_OK, T_BROKEN, T_FLAP, T_RANDOM };

struct world {
	/* touch (sec_ts_pm_suspend) */
	struct e9810_tlp_state ts;
	unsigned int susp_fails, t_refusals;
	/* display (dp_suspend) */
	unsigned int stuck_refusals, d_refusals;
	int fallback, stuck;
};

static int touch_suspend(struct world *w, int established)
{
	/* the screen-off plan's outcome: established or not */
	w->ts.lp_ok = established;
	w->ts.ic_flags = established ? w->ts.want_flags : 0;
	w->ts.wake_on = established ? w->ts.may_wake : 0;
	if (mut_touch_nofb) {
		if (!e9810_tlp_lp_target(&w->ts) || e9810_tlp_lp_established(&w->ts))
			return 0;
		w->t_refusals++;
		return -1;
	}
	switch (e9810_tlp_suspend_decide(&w->ts, &w->susp_fails)) {
	case E9810_TLP_SUSP_ABORT:
		w->t_refusals++;
		return -1;
	case E9810_TLP_SUSP_FALLBACK:
		w->ts.fallback = 1;	/* ts->lp_fallback: SENSE_OFF, no wake */
		return 0;
	default:
		if (mut_old_reset)
			w->susp_fails = 0;	/* r0: an accepted attempt refilled the budget */
		return 0;
	}
}

static int display_suspend(struct world *w, int s2idle)
{
	int left_on = w->stuck;

	if (e9810_dp_suspend_abort(0, left_on, w->stuck_refusals, s2idle)) {
		if (left_on && !w->fallback) {
			w->stuck_refusals++;
			if (!mut_disp_nofb && e9810_dp_fallback(w->stuck_refusals))
				w->fallback = 1;
		}
		w->d_refusals++;
		return -1;
	}
	return 0;
}

/* one screen-off; returns the number of the attempt that suspended (1-based), 0 = none in 40 */
static int run(int order, int tfault, int dstuck, int forced_s2idle, unsigned int seed,
	       int *max_row, struct world *out)
{
	struct world w;
	int a, row = 0;

	memset(&w, 0, sizeof(w));
	w.ts.want_off = 1;
	w.ts.want_flags = E9810_LP_SPAY;
	w.ts.may_wake = 1;
	w.ts.aod_ic = w.ts.aod_want = 0;
	w.stuck = dstuck;
	srand(seed);
	*max_row = 0;
	for (a = 1; a <= 40; a++) {
		int est, s2idle, r = 0;

		est = tfault == T_OK ? 1 : tfault == T_BROKEN ? 0 :
		      tfault == T_FLAP ? (a & 1) : (rand() & 1);
		/* the arbiter: the display fallback vetoes deep (display-domain-on) */
		s2idle = forced_s2idle || (w.fallback && !mut_noveto);
		if (w.fallback && !s2idle)
			CHECK(0, "deep attempted in the display fallback");
		if (order == 0) {
			r = touch_suspend(&w, est);
			if (!r)
				r = display_suspend(&w, s2idle);
		} else {
			r = display_suspend(&w, s2idle);
			if (!r)
				r = touch_suspend(&w, est);
		}
		if (r) {
			row++;
			if (row > *max_row)
				*max_row = row;
			continue;
		}
		if (w.stuck)
			CHECK(s2idle, "the display domain stuck on but a deep sleep went ahead");
		*out = w;
		return a;
	}
	*out = w;
	return 0;
}

static int sweep(void)
{
	int order, tf, ds, fs, worst = 0, latest = 0, worst_mode[2] = { 0, 0 };
	unsigned int seed;

	fails = 0;
	for (order = 0; order < 2; order++)
		for (tf = T_OK; tf <= T_RANDOM; tf++)
			for (ds = 0; ds < 2; ds++)
				for (fs = 0; fs < 2; fs++)
					for (seed = 1; seed <= (tf == T_RANDOM ? 2000u : 1u); seed++) {
						struct world w;
						int mr, at = run(order, tf, ds, fs, seed, &mr, &w);

						CHECK(at > 0, "order %d touch %d display %d s2idle %d: never suspends", order, tf, ds, fs);
						CHECK(mr <= 4, "order %d touch %d display %d %s seed %u: %d refusals in a row", order, tf, ds, fs ? "s2idle" : "deep", seed, mr);
						CHECK(at > 0 && at <= 5, "order %d touch %d display %d %s: suspended at attempt %d", order, tf, ds, fs ? "s2idle" : "deep", at);
						CHECK(w.d_refusals <= 2 && w.t_refusals <= 2, "touch %u display %u refusals", w.t_refusals, w.d_refusals);
						if (mr > worst_mode[fs])
							worst_mode[fs] = mr;
						if (mr > worst)
							worst = mr;
						if (at > latest)
							latest = at;
					}
	printf("  worst refusals in a row %d (deep requested %d, s2idle %d), latest suspending attempt %d\n",
	       worst, worst_mode[0], worst_mode[1], latest);
	return fails == 0;
}

int main(void)
{
	int ok, bad = 0;

	ok = sweep();
	printf("int14-refusal-model: %lu checks, %lu failures\n", checks, fails);
	bad |= !ok;
	mut_touch_nofb = 1;
	printf("mutation touch-no-fallback: %s\n", sweep() ? "NOT caught" : "caught");
	bad |= fails == 0;
	mut_touch_nofb = 0;
	mut_disp_nofb = 1;
	printf("mutation display-no-fallback: %s\n", sweep() ? "NOT caught" : "caught");
	bad |= fails == 0;
	mut_disp_nofb = 0;
	mut_noveto = 1;
	printf("mutation fallback-without-deep-veto: %s\n", sweep() ? "NOT caught" : "caught");
	bad |= fails == 0;
	mut_noveto = 0;
	mut_old_reset = 1;
	printf("mutation r0-refill-on-accept: %s\n", sweep() ? "NOT caught" : "caught");
	bad |= fails == 0;
	mut_old_reset = 0;
	printf("int14-refusal-model: %s\n", bad ? "FAIL" : "PASS");
	return bad;
}
