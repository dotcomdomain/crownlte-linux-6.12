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
 *  - with a touch IC that is consistently broken or fine: at most 4 refused
 *    suspends in a row (2 + 2) and a suspend by the 5th attempt;
 *  - with a flapping IC (low power established on some attempts only): an
 *    attempt where touch is fine resets its count (hw-6) even if the display
 *    then aborts it, and the display aborts at most 2: at most 8 in a row
 *    (2 + 1 + 2 + 1 + 2) and a suspend by the 9th attempt;
 *  - display refuses at most 2 per screen-off (touch at most 2 between two
 *    attempts it accepts);
 *  - in the display fallback a deep attempt never happens (vetoed) and
 *    an s2idle goes ahead with the domain on.
 * Mutations (each must FAIL): touch never falls back; display never falls
 * back; the display fallback does not veto deep.
 *
 * Documentation/crownlte/integration-14.md section 3.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "exynos9810-display-model.h"
#include "exynos9810-touch-lp-model.h"

static int mut_touch_nofb, mut_disp_nofb, mut_noveto;
static unsigned long checks, fails;

#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; \
	if (fails < 20 && !mut_touch_nofb && !mut_disp_nofb && !mut_noveto) { \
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
	int order, tf, ds, fs, worst = 0, latest = 0;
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
						/* a flapping IC: an established attempt resets the touch count even when the display then aborts it */
						int flap = tf == T_FLAP || tf == T_RANDOM, lim = flap ? 8 : 4;

						CHECK(mr <= lim, "order %d touch %d display %d s2idle %d seed %u: %d refusals in a row (bound %d)", order, tf, ds, fs, seed, mr, lim);
						CHECK(at > 0 && at <= lim + 1, "order %d touch %d display %d: suspended at attempt %d", order, tf, ds, at);
						CHECK(w.d_refusals <= 2 && w.t_refusals <= (flap ? 6u : 2u), "touch %u display %u refusals", w.t_refusals, w.d_refusals);
						if (mr > worst)
							worst = mr;
						if (at > latest)
							latest = at;
					}
	printf("  worst refusals in a row %d, latest suspending attempt %d\n", worst, latest);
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
	printf("int14-refusal-model: %s\n", bad ? "FAIL" : "PASS");
	return bad;
}
