// SPDX-License-Identifier: GPL-2.0
/*
 * Host state-machine model of the crownlte sleep-2 display path (Sol R1):
 * the screen off/on sequence of dpu_power.c with its unwind, the
 * first-off calibration gate, retries, commits, system suspend, the
 * brightness worker and touch sensing, all driven through the pure
 * decisions of <soc/samsung/exynos9810-display-model.h> with failures
 * injected at every step. Invariants are checked after every event;
 * liveness once the failures stop. Documentation/crownlte/sleep-2.md
 * section 12.
 */
#include <stdio.h>
#include <string.h>
#include "exynos9810-display-model.h"

static int checks, fails;
static int tot[2][8];
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; if (fails < 30) { printf("FAIL: " __VA_ARGS__); printf("\n"); } } } while (0)

static unsigned int rng = 12345;
static unsigned int rnd(unsigned int n)
{
	rng = rng * 1103515245u + 12345u;
	return (rng >> 16) % n;
}
static int chance(unsigned int pct, int enabled)
{
	return enabled && rnd(100) < pct;
}

/* ---- the display ------------------------------------------------------- */

enum { ON, OFF, FAILED };
struct hw {
	int domain, phy_iso, dsim, decon, panel_awake, lit, te, mmu;
	int dma;			/* a fetch may be outstanding (R2-S1) */
};
struct dp {
	struct hw h;
	int domain_level, state, want_on, calib, golden, retries, inject;
	int hw_touched_off;		/* commits that touched DECON while off */
	unsigned int active, programmed;	/* frame ids */
	int ons, offs, unwinds, refused;
	int bypass_with_dma, dma_refusals, suspend_aborts;
	/* R3: master DMA verdict, calibration recovery, retry deadline, wakeup source */
	int dma_busy, calib_pending, retry_armed, aborts_since_retry;
	unsigned long now, retry_at, ws_until;
	int suspends_blocked, supplier_bypass_busy, calibrations;
	/*
	 * sleep-3 R4 (Sol R4-S6): refused suspends in a row with the domain
	 * stuck on, the fallback, persistent faults (domain off failing, DMA
	 * never idle), the mutant without the bound, what slept how
	 */
	unsigned int refusals;
	int fallback, pd_stuck, dma_stuck, nobound, stuck_hold;
	int oldhold;		/* mutant: the R3 hold, renewed by every failed retry */
	int oldreset;		/* mutant: the R4 clear in every successful screen on */
	int f8a5;		/* mutant: the R5 clear (fresh request, resume) */
	int sleeps, sleeps_domain_on, mmu_kept;
};

static void hw_on_ok(struct hw *h)
{
	CHECK(h->domain && h->mmu && h->dsim && !h->phy_iso && h->decon && h->lit && h->panel_awake,
	      "screen ON with hardware not up");
}

static int hw_safe(const struct dp *p)
{
	const struct hw *h = &p->h;

	if (h->lit || h->decon || h->panel_awake)
		return 0;
	if (p->domain_level && (h->domain || !h->phy_iso || h->te || h->mmu || h->dsim))
		return 0;
	return 1;
}

/* domain off: SysMMU first (S1), may fail -> back on */
static int dp_domain_off(struct dp *p)
{
	struct hw *h = &p->h;

	/* R2-S1: the bypass only with DECON stopped and the DMA idle */
	if (!e9810_dp_dma_idle(h->decon, h->dma)) {
		p->dma_refusals++;
		p->dma_busy = 1;	/* R3-S1: the SysMMU must not bypass either */
		return -1;		/* translation kept, domain on */
	}
	p->dma_busy = 0;
	if (h->dma || h->decon)
		p->bypass_with_dma++;
	h->mmu = 0;
	if (chance(3, p->inject) || p->pd_stuck) {
		h->mmu = 1;		/* still powered: restored */
		return -1;
	}
	h->domain = 0;
	return 0;
}

static int dp_domain_on(struct dp *p)
{
	struct hw *h = &p->h;

	if (chance(3, p->inject))
		return -1;
	h->domain = 1;
	if (chance(3, p->inject)) {	/* SysMMU restore failed: domain off again */
		h->domain = 0;
		return -1;
	}
	h->mmu = 1;
	return 0;
}

static int dp_off(struct dp *p)
{
	struct hw *h = &p->h;
	int err = 0, calib_now;

	if (p->state == OFF)
		return 0;
	if (p->domain_level && !h->domain) {
		p->dma_busy = 0;	/* no DMA without power: verdict cleared */
		goto done;
	}
	if (p->state == ON) {
		/* a calibration read fails more often before the first success */
		calib_now = !chance(p->calib ? 20 : 60, p->inject);
		if (calib_now) {
			p->calib = 1;
			p->calib_pending = 0;
		}
		if (e9810_dp_off_gate(p->calib, calib_now)) {
			p->calib_pending = 1;	/* R3-S5 */
			p->refused++;
			hw_on_ok(h);	/* untouched, still on */
			return -11;
		}
		p->golden = 1;
	}
	/* DECON stop may time out; an idle DECON may leave a channel busy (IDMA reset) */
	h->decon = chance(3, p->inject);
	h->dma = h->decon || (chance(3, p->inject) && chance(50, 1)) || p->dma_stuck;
	if (h->decon)
		err = -1;		/* "DECON stop" error: FAILED */
	h->lit = 0;
	h->panel_awake = 0;
	if (p->domain_level) {
		h->dsim = 0;
		h->phy_iso = 1;
		h->te = 0;
		if (dp_domain_off(p))
			err = -1;
	}
done:
	p->state = err ? FAILED : OFF;
	if (!err && (!p->domain_level || !h->domain)) {	/* dp_fallback_clear(), domain off */
		p->refusals = 0;
		p->fallback = 0;
		p->stuck_hold = 0;
	}
	p->offs++;
	return err;
}

/* the dp_on() step order with the done bits set before each attempt */
static int dp_on(struct dp *p)
{
	struct hw *h = &p->h;
	unsigned int done = 0, u;
	int k, cleanup_ok = 1;

	if (p->state == ON)
		return 0;
	if (!p->calib || !p->golden)
		goto fail_unlocked;
	if (p->domain_level) {
		if (!h->domain && dp_domain_on(p))
			goto fail;
		done |= E9810_DP_DOMAIN | E9810_DP_TE;
		h->te = 1;
		done |= E9810_DP_DSIM;
		h->phy_iso = 0;
		h->dsim = 1;		/* may be half done */
		if (chance(4, p->inject))
			goto fail;
	}
	done |= E9810_DP_PANEL;
	h->panel_awake = 1;
	if (chance(4, p->inject))
		goto fail;
	done |= E9810_DP_DECON;
	h->decon = 1;
	h->dma = 1;
	if (chance(4, p->inject))
		goto fail;
	done |= E9810_DP_LIT;
	h->lit = 1;
	if (chance(4, p->inject))
		goto fail;
	p->programmed = p->active;	/* windows of d->active (commit_lock held) */
	p->state = ON;
	if (p->oldreset) {		/* mutant: the R4 clear in every screen on */
		p->refusals = 0;
		p->fallback = 0;
		p->stuck_hold = 0;
	}
	p->retries = 0;
	p->ons++;
	hw_on_ok(h);
	return 0;
fail:
	u = e9810_dp_unwind(done, p->domain_level, h->domain || !p->domain_level);
	p->unwinds++;
	for (k = 0; k < 7; k++) {
		unsigned int b = 1u << k;

		if (!(u & b))
			continue;
		if (b == E9810_UNDO_DECON) {
			h->decon = chance(3, p->inject);	/* stop may time out */
			h->dma = h->decon;
			if (h->decon)
				cleanup_ok = 0;		/* kernel: "cleanup FAILED at DECON stop" */
		}
		if (b == E9810_UNDO_PANEL)
			h->panel_awake = h->lit = 0;
		if (b == E9810_UNDO_DSIM)
			h->dsim = 0;
		if (b == E9810_UNDO_PHY)
			h->phy_iso = 1;
		if (b == E9810_UNDO_TE)
			h->te = 0;
		if (b == E9810_UNDO_DOMAIN && dp_domain_off(p))
			cleanup_ok = 0;
	}
	/* S6: a clean unwind always ends in the stopped, isolated, off state */
	if (cleanup_ok)
		CHECK(hw_safe(p), "unwind left hardware up (done %#x undo %#x)", done, u);
fail_unlocked:
	p->state = FAILED;
	return -1;
}

/*
 * Sol R6-S6: no screen on clears the refusal count (only dp_off() with the
 * domain off). The f8a5 mutant keeps the R5 rule: a "fresh" request (screen
 * not on) and the resume's screen on cleared it, and so did every duplicate
 * unblank after a refused suspend.
 */
static void dp_fallback_clear(struct dp *p)
{
	p->refusals = 0;
	p->fallback = 0;
	p->stuck_hold = 0;
}

/* dpu_power_set(on), also a duplicate unblank (fb_blank() forwards them) */
static int dp_on_req(struct dp *p)
{
	int fresh = p->state != ON, r;

	p->want_on = 1;
	if (p->state == FAILED)
		dp_off(p);		/* down first, as dpu_power_set() */
	r = dp_on(p);
	if (p->f8a5 && !r && fresh)
		dp_fallback_clear(p);
	return r;
}

/* dpu_power_resume(): the screen on after a suspend that went ahead */
static int dp_on_resume(struct dp *p)
{
	int r = dp_on(p);

	if (p->f8a5 && !r)
		dp_fallback_clear(p);
	return r;
}

/* dp_schedule_retry(): one deadline per backoff step; the wakeup source */
static void dp_schedule(struct dp *p)
{
	if (!e9810_dp_retry_needed(p->state == ON, p->state == FAILED, p->want_on,
				   p->calib_pending)) {
		p->retry_armed = 0;
		p->ws_until = 0;
		p->aborts_since_retry = 0;	/* recovery complete */
		return;
	}
	if (!p->retry_armed) {
		p->retry_at = p->now + e9810_dp_retry_ms(p->retries);
		p->retry_armed = 1;
	}
	if (p->oldhold ? (p->calib_pending || p->dma_busy ||
			  (p->domain_level && p->state != ON && p->h.domain)) :
	    e9810_dp_hold_suspend(p->calib_pending,
				  p->stuck_hold && (p->dma_busy ||
				  (p->domain_level && p->state != ON && p->h.domain)), p->fallback))
		/* pm_wakeup_ws_event(delay + slack) is relative: an overdue retry still gets it */
		p->ws_until = (p->retry_at > p->now ? p->retry_at : p->now) + 200;
	else
		p->ws_until = 0;	/* __pm_relax() */
}

/* dp_calibrate(): the calibration alone, the screen staying on */
static int dp_calibrate(struct dp *p)
{
	p->calibrations++;
	if (chance(50, p->inject))
		return -1;
	p->calib = 1;
	p->calib_pending = 0;
	return 0;
}

static void dp_retry(struct dp *p)
{
	p->retry_armed = 0;
	p->aborts_since_retry = 0;
	p->stuck_hold = 0;		/* R4: the refusal is answered */
	if (p->state == FAILED && p->want_on) {
		p->retries++;
		dp_off(p);
		dp_on(p);
	} else if (p->state != OFF && !p->want_on) {
		p->retries++;
		if (!dp_off(p))
			p->retries = 0;
	} else if (p->state == ON && p->calib_pending) {
		p->retries++;
		if (!dp_calibrate(p))
			p->retries = 0;
	}
	dp_schedule(p);
}

/* the SysMMU (supplier) system suspend after DECON's (R3-S1) */
static int sysmmu_sys_suspend(struct dp *p, int s2idle)
{
	if (!p->domain_level || !p->h.domain || !p->h.mmu)
		return 0;		/* domain off: mpd_off, registers skipped */
	if (p->dma_busy && s2idle) {
		p->mmu_kept++;		/* R4: kept_s2idle, translation untouched */
		return 0;
	}
	if (p->dma_busy)
		return -16;		/* exynos_sysmmu_suspend(): -EBUSY, no bypass */
	if (p->h.dma || p->h.decon)
		p->supplier_bypass_busy++;
	p->h.mmu = 0;			/* __sysmmu_disable(): bypass */
	return 0;
}

static void dp_commit(struct dp *p, unsigned int id)
{
	/* S2: the gate before any register access, under hw_lock */
	if (e9810_dp_commit_ok(p->state == ON, p->h.domain || !p->domain_level)) {
		CHECK(p->h.domain || !p->domain_level, "commit with the domain off");
		p->programmed = id;
		p->active = id;		/* S3: published under commit_lock */
	} else if (!p->h.domain && p->domain_level) {
		/* dropped: nothing touched */
	}
	if (p->state != ON && p->domain_level && !p->h.domain && p->programmed == id && id)
		p->hw_touched_off++;
}

/*
 * One system suspend attempt: the sleep driver's arbiter (deep unless a
 * veto: display-domain-on in the display fallback, another veto at
 * random), then DECON's suspend (dp_suspend()), the SysMMU's, the sleep and
 * the resume. -1 held off by the wakeup source, 0 aborted, 1 slept.
 * The checks are skipped for the nobound mutant, which must fail the
 * bounded-sleep check instead.
 */
static int sys_suspend_attempt(struct dp *p)
{
	int s, s2idle, left_on, suspended_on, overdue;
	int checks_on = !p->nobound && !p->oldhold;

	if (p->now < p->ws_until) {
		p->suspends_blocked++;	/* R3-S5: wakeup source held */
		return -1;
	}
	/*
	 * R6: the retry is due but has not run (it runs late): dp_suspend()
	 * cancels it and does its screen off itself, then re-arms it at delay 0
	 */
	overdue = p->retry_armed && p->now >= p->retry_at;
	s2idle = p->fallback || chance(30, 1);	/* arbiter, before anything suspends */
	suspended_on = p->want_on;
	s = p->state != OFF ? dp_off(p) : 0;
	left_on = p->domain_level && p->h.domain;
	if (e9810_dp_suspend_abort(s == -11, left_on, p->nobound ? 0 : p->refusals, s2idle)) {
		unsigned long at = p->retry_at;
		int armed = p->retry_armed;

		if (s != -11 && left_on && !p->fallback) {
			p->refusals++;
			p->stuck_hold = 1;
			p->fallback = e9810_dp_fallback(p->refusals);
		}
		p->suspend_aborts++;
		p->aborts_since_retry++;
		dp_schedule(p);
		if (checks_on) {
			/* R3-S5: the backoff deadline survives the attempt */
			CHECK(!armed || p->retry_at == at, "suspend attempt moved the retry deadline");
			/* stuck refusals are bounded by the count instead (next check) */
			CHECK(p->aborts_since_retry <= 1 || overdue || (s != -11 && left_on),
			      "suspend spinning before the retry (state %d want %d calib_pending %d dma_busy %d domain %d armed %d at %lu now %lu ws %lu s %d)",
			      p->state, p->want_on, p->calib_pending, p->dma_busy, p->h.domain,
			      p->retry_armed, p->retry_at, p->now, p->ws_until, s);
			/* R4: the abort that enters the fallback releases the hold */
			CHECK(p->now < p->ws_until || p->fallback, "aborted suspend without a wakeup source");
			CHECK(!left_on || s == -11 || p->refusals <= E9810_DP_STUCK_REFUSALS,
			      "R4: more stuck refusals than the bound");
		}
		return 0;
	}
	if (sysmmu_sys_suspend(p, s2idle)) {
		if (checks_on)
			CHECK(0, "R3-S1: supplier refused after DECON accepted");
		return 0;
	}
	if (checks_on) {
		CHECK(p->state != ON, "system sleep with the screen lit");
		/* R3/R4: never SYS_SLEEP with the domain on; s2idle only in the fallback */
		CHECK(!left_on || s2idle, "deep sleep with the DPU domain on");
		CHECK(!left_on || p->fallback, "s2idle with the domain on before the bound");
		CHECK(!p->h.dma || !left_on || p->h.mmu, "R4: DMA outstanding without translation in s2idle");
	}
	p->sleeps++;
	if (left_on)
		p->sleeps_domain_on++;
	/* resume: the SysMMU first (no register access with mpd_off), then DECON */
	if (p->domain_level && p->h.domain && !p->h.mmu)
		p->h.mmu = 1;
	if (suspended_on)
		dp_on_resume(p);
	dp_schedule(p);
	return 1;
}

/*
 * Sol R4-R6-S6: a persistent fault keeps the domain on (@dma: DMA never
 * idle, else cal_pd_control(off) failing) while suspend attempts keep
 * coming, for every want_on pattern: 0 the screen wanted off (blanked
 * first), 1 wanted on throughout (the retry's automatic screen ons in
 * between: R5), 2 random explicit unblank/blank requests, interleaved
 * before or after a due retry at random, 3 a duplicate unblank after every
 * refused suspend, before its retry (R6: fb_blank() forwards them).
 * Refusals held off by the wakeup source are no attempts. Checked: the
 * first sleep within E9810_DP_STUCK_REFUSALS + 1 attempts and never more
 * than E9810_DP_STUCK_REFUSALS refusals in a row (*@max_run) for every
 * pattern (no request restarts the count), and the sleeps keep coming.
 * Returns the attempts until the first sleep, or -1 if none.
 */
static int stuck_scenario(struct dp *p, int dma, int pattern, int *max_run)
{
	int j, r, attempts = 0, first = -1, run = 0, sleeps = 0, late;

	*max_run = 0;
	p->inject = 0;
	if (p->state != ON)
		dp_on_req(p);
	for (j = 0; j < 5 && p->state != ON; j++)
		dp_retry(p);
	CHECK(p->state == ON, "stuck scenario: no screen on to start from");
	p->dma_stuck = dma;
	p->pd_stuck = !dma;
	if (pattern != 1 && pattern != 3) {
		p->want_on = 0;	/* blank: the screen off fails, domain on */
		dp_off(p);
	}
	dp_schedule(p);
	for (j = 0; j < 6000 && sleeps < 4; j++) {
		p->now += 1000;
		late = pattern == 2 && rnd(2);	/* a request before the due retry */
		if (!late && p->retry_armed && p->now >= p->retry_at)
			dp_retry(p);
		if (pattern == 2 && chance(15, 1)) {
			/* userspace: an unblank (maybe a duplicate) or a blank */
			if (rnd(2)) {
				dp_on_req(p);
			} else {
				p->want_on = 0;
				dp_off(p);
			}
			dp_schedule(p);
			if (late && p->retry_armed && p->now >= p->retry_at)
				dp_retry(p);
			continue;
		}
		if (late && p->retry_armed && p->now >= p->retry_at)
			dp_retry(p);
		r = sys_suspend_attempt(p);
		if (r < 0)
			continue;
		attempts++;
		if (r == 1) {
			sleeps++;
			if (first < 0)
				first = attempts;
			run = 0;
		} else {
			if (++run > *max_run)
				*max_run = run;
			if (pattern == 3) {
				/* after thaw: a duplicate unblank cancels the pending retry */
				dp_on_req(p);
				dp_schedule(p);
			}
		}
	}
	return sleeps >= 4 ? first : -1;
}

static void fb_init(struct dp *p, unsigned int seed)
{
	memset(p, 0, sizeof(*p));
	rng = seed;
	p->domain_level = 1;
	p->h = (struct hw){ 1, 0, 1, 1, 1, 1, 1, 1, 0 };
	p->state = ON;
	p->want_on = 1;
	p->calib = p->golden = 1;
}

static void run_fallback(unsigned int seed)
{
	static const char * const pat[] = { "want off", "want on", "toggling", "duplicate unblanks" };
	struct dp p;
	int dma, pattern, n, run;

	for (dma = 0; dma < 2; dma++) {
		for (pattern = 0; pattern < 4; pattern++) {
			fb_init(&p, seed);
			n = stuck_scenario(&p, dma, pattern, &run);
			CHECK(n > 0 && n <= E9810_DP_STUCK_REFUSALS + 1 &&
			      run <= E9810_DP_STUCK_REFUSALS,
			      "R6 (%s stuck, %s): no sleep within the bound (first %d, longest refusal run %d)",
			      dma ? "DMA" : "domain off", pat[pattern], n, run);
			CHECK(p.sleeps_domain_on >= 1 && (!dma || p.mmu_kept),
			      "R4: the fallback sleeps with the domain on (translation kept for DMA)");
			/* the fault clears: the next successful screen off ends the fallback */
			p.pd_stuck = p.dma_stuck = 0;
			if (p.state == OFF)
				dp_on_req(&p);
			p.want_on = 0;
			dp_off(&p);
			CHECK(p.state == OFF && !p.fallback && !p.refusals && !p.h.domain,
			      "R4: fallback not ended by the successful screen off");
		}
		/* mutants: no bound / the R3 hold / the R4 clear in the retry's screen on */
		fb_init(&p, seed);
		p.nobound = 1;
		CHECK(stuck_scenario(&p, dma, 0, &run) < 0, "mutant (no bound) slept with a stuck domain");
		fb_init(&p, seed);
		p.oldhold = 1;
		CHECK(stuck_scenario(&p, dma, 0, &run) < 0, "mutant (R3 hold renewed by every retry) slept");
		fb_init(&p, seed);
		p.oldreset = 1;
		n = stuck_scenario(&p, dma, 1, &run);
		CHECK(n < 0 || run > E9810_DP_STUCK_REFUSALS,
		      "mutant (R4 reset in the retry's screen on) not caught (first %d, run %d)", n, run);
		fb_init(&p, seed);
		p.f8a5 = 1;
		n = stuck_scenario(&p, dma, 3, &run);
		CHECK(n < 0 || n > E9810_DP_STUCK_REFUSALS + 1 || run > E9810_DP_STUCK_REFUSALS,
		      "mutant (R5 fresh-request clear, duplicate unblanks) not caught (first %d, run %d)",
		      n, run);
	}
}

static void run_display(int domain_level, unsigned int seed)
{
	struct dp p;
	int i;
	unsigned int id = 0;

	memset(&p, 0, sizeof(p));
	rng = seed;
	p.domain_level = domain_level;
	p.h = (struct hw){ 1, 0, 1, 1, 1, 1, 1, 1, 1 };
	p.state = ON;
	p.want_on = 1;
	p.inject = 1;
	for (i = 0; i < 4000; i++) {
		int late;

		p.now += rnd(800);
		/*
		 * the retry work fires at its deadline, before or (R6) after the
		 * event of this step: a request may beat a due retry and the
		 * reverse
		 */
		late = rnd(2);
		if (!late && p.retry_armed && p.now >= p.retry_at)
			dp_retry(&p);
		switch (rnd(7)) {
		case 0:
			p.want_on = 0;
			dp_off(&p);
			dp_schedule(&p);
			break;
		case 1:
			dp_on_req(&p);	/* dpu_power_set(on): down first from FAILED */
			dp_schedule(&p);
			break;
		case 2:
		case 5:		/* system suspend attempts (Android / autosleep) */
			sys_suspend_attempt(&p);
			break;
		case 3:
			dp_commit(&p, ++id);
			break;
		default:
			if (p.retry_armed)
				break;	/* the work is queued: it runs at its deadline */
			dp_retry(&p);
			break;
		}
		if (late && p.retry_armed && p.now >= p.retry_at)
			dp_retry(&p);
		/* invariants after every event */
		if (p.state == ON)
			hw_on_ok(&p.h);
		if (p.state == OFF)
			CHECK(hw_safe(&p), "state OFF with hardware up");
		CHECK(!p.hw_touched_off, "a commit touched DECON while off");
		CHECK(!p.bypass_with_dma, "R2-S1: SysMMU bypass with DMA outstanding");
		CHECK(!p.supplier_bypass_busy, "R3-S1: SysMMU suspend bypass with DMA outstanding");
		CHECK(!(p.calib_pending && p.state == ON && !p.retry_armed),
		      "R3-S5: calibration recovery without a retry");
		CHECK(!(p.h.mmu && p.domain_level && !p.h.domain), "SysMMU on with the domain off");
		CHECK(!(p.h.domain && p.domain_level && !p.h.mmu && p.state == ON),
		      "translation off while scanning");
		if (p.state == ON)
			CHECK(p.programmed == p.active, "scanning a frame other than d->active");
	}
	/* liveness: failures stop -> the wanted state is reached */
	p.inject = 0;
	p.want_on = 1;
	if (p.state == ON && p.calib_pending) {
		dp_retry(&p);
		CHECK(!p.calib_pending, "R3-S5: calibration not recovered with the screen on");
	}
	if (p.state != ON)
		dp_on_req(&p);
	for (i = 0; i < 5 && p.state != ON; i++)
		dp_retry(&p);
	CHECK(p.state == ON, "no screen on after the failures stopped (state %d)", p.state);
	p.want_on = 0;
	dp_off(&p);
	CHECK(p.state == OFF && hw_safe(&p), "no clean screen off after the failures stopped");
	/* a failed off while the screen should stay off is retried to a clean off */
	p.inject = 1;
	for (i = 0; i < 200; i++) {
		dp_on_req(&p);
		p.want_on = 0;
		dp_off(&p);
		if (p.state != OFF) {
			p.inject = 0;
			dp_retry(&p);
			CHECK(p.state == OFF && hw_safe(&p), "failed off not retried to a clean off");
			p.inject = 1;
		}
	}
	tot[domain_level][0] += p.ons;
	tot[domain_level][1] += p.offs;
	tot[domain_level][2] += p.unwinds;
	tot[domain_level][3] += p.refused;
	tot[domain_level][4] += p.dma_refusals;
	tot[domain_level][5] += p.suspend_aborts;
	tot[domain_level][6] += p.suspends_blocked;
	tot[domain_level][7] += p.calibrations;
}

/* ---- brightness worker --------------------------------------------------- */

static void run_brightness(unsigned int seed)
{
	unsigned long now = (unsigned long)-3000, last = now - 20, next_run = 0;
	unsigned int req = 0, sent = 0;
	int table = seed & 1, req_set = 0, pending = 0, i;
	unsigned long prev_send = 0;
	int have_prev = 0;

	rng = seed;
	for (i = 0; i < 20000; i++) {
		now += 1 + rnd(3);
		if (rnd(4) == 0) {	/* a request: queued with the old 'last' */
			req = rnd(50000);
			req_set = 1;
			if (!pending) {
				next_run = now + e9810_pb_wait(now, last, 20);
				pending = 1;
			}
		}
		if (pending && (long)(now - next_run) >= 0) {
			unsigned long w = e9810_pb_wait(now, last, 20);

			pending = 0;
			if (w) {	/* S8: the worker re-checks under panel_lock */
				next_run = now + w;
				pending = 1;
				continue;
			}
			sent = e9810_pb_hw_level(table, req_set, req, 20000, 44700, 44700);
			if (have_prev)
				CHECK((long)(now - prev_send) >= 20, "sequences %ld ticks apart",
				      (long)(now - prev_send));
			CHECK(table || sent == 44700, "S7: level %u without the 4.9 tables", sent);
			CHECK(sent >= (table && req_set ? 20000 : 44700) && sent <= 44700,
			      "level %u out of range", sent);
			prev_send = now;
			have_prev = 1;
			last = now + rnd(3);	/* the sequence takes time */
		}
	}
}

/* ---- touch ---------------------------------------------------------------- */

static void run_touch(unsigned int seed)
{
	struct e9810_ts_state s = { 0 };
	int i, k, fail_i2c = 1, retry_due = 0;

	rng = seed;
	for (i = 0; i < 6000; i++) {
		unsigned int a;

		switch (rnd(5)) {
		case 0:
			s.want_off = 1;
			break;
		case 1:
			s.want_off = 0;
			break;
		case 2:
			s.pm_suspended = !s.pm_suspended;
			break;
		default:
			if (!retry_due)
				continue;
			break;
		}
		if (i > 5000)
			fail_i2c = 0;
		/* sec_ts_screen_apply() */
		a = e9810_ts_plan(&s);
		retry_due = 0;
		for (k = 0; k < 4; k++) {
			unsigned int b = 1u << k;

			if (!(a & b))
				continue;
			if (b == E9810_TS_IRQ_OFF)
				s.irq_off = 1;
			if (b == E9810_TS_SENSE_OFF) {
				if (chance(30, fail_i2c)) {
					retry_due = 1;
					break;
				}
				s.ic_off = 1;
			}
			if (b == E9810_TS_SENSE_ON) {
				if (chance(30, fail_i2c)) {
					retry_due = 1;
					break;	/* IRQ stays off */
				}
				s.ic_off = 0;
			}
			if (b == E9810_TS_IRQ_ON)
				s.irq_off = 0;
		}
		/* S9: an enabled IRQ only with the screen on and the IC sensing */
		CHECK(s.irq_off || (!s.want_off && !s.pm_suspended && !s.ic_off),
		      "touch IRQ on while off / IC not sensing");
		CHECK(retry_due || e9810_ts_settled(&s), "unsettled touch without a retry");
	}
	/* liveness: retries until settled, then the wanted state holds */
	for (i = 0; i < 3 && !e9810_ts_settled(&s); i++) {
		unsigned int a = e9810_ts_plan(&s);

		if (a & E9810_TS_IRQ_OFF)
			s.irq_off = 1;
		if (a & E9810_TS_SENSE_OFF)
			s.ic_off = 1;
		if (a & E9810_TS_SENSE_ON)
			s.ic_off = 0;
		if (a & E9810_TS_IRQ_ON)
			s.irq_off = 0;
	}
	CHECK(e9810_ts_settled(&s), "touch not settled");
	CHECK(s.want_off || s.pm_suspended ? s.irq_off && s.ic_off : !s.irq_off && !s.ic_off,
	      "touch not in the wanted state");
}

/* ---- sleep-3: the screen on/off step order against the prerequisites ---- */

struct s3_step {
	unsigned int st, gives;	/* readiness its readback confirms */
};

/* dpu_power.c dp_domain(on) + dp_dsim_init() + dp_on(), in that order */
static const struct s3_step s3_on[] = {
	{ E9810_ST_PD_ON, E9810_RDY_PD }, { E9810_ST_CLK, E9810_RDY_CLK },
	{ E9810_ST_SYSMMU, E9810_RDY_MMU }, { E9810_ST_TE, 0 },
	{ E9810_ST_DPHY_RST, E9810_RDY_DPHY }, { E9810_ST_PHY_ISO, E9810_RDY_ISO },
	{ E9810_ST_DSIM_RST, 0 }, { E9810_ST_DPHY_CFG, 0 }, { E9810_ST_PLL, 0 },
	{ E9810_ST_DSIM_CFG, 0 }, { E9810_ST_LP11, E9810_RDY_LINK },
	{ E9810_ST_DECON_INIT, 0 }, { E9810_ST_WINDOWS, 0 }, { E9810_ST_PANEL_RESET, 0 },
	{ E9810_ST_HS, E9810_RDY_HS }, { E9810_ST_PANEL_INIT, 0 },
	{ E9810_ST_DECON_START, 0 }, { E9810_ST_FRAME, 0 }, { E9810_ST_DISPLAY_ON, 0 },
};

/* dp_off() + dp_domain(off) from a screen that is on */
static const struct s3_step s3_off[] = {
	{ E9810_ST_OFF_START, 0 }, { E9810_ST_OFF_DECON, 0 }, { E9810_ST_OFF_PANEL, 0 },
	{ E9810_ST_OFF_DSIM, 0 }, { E9810_ST_OFF_ISO, 0 }, { E9810_ST_OFF_DMA, 0 },
	{ E9810_ST_OFF_SYSMMU, 0 }, { E9810_ST_OFF_CLK, 0 }, { E9810_ST_PD_OFF, 0 },
};

/* returns the index of the first step whose needs are not met, or -1 */
static int s3_walk(const struct s3_step *seq, int n, unsigned int ready, int drop_dphy)
{
	int i;

	for (i = 0; i < n; i++) {
		if (!e9810_dp_step_ok(seq[i].st, ready))
			return i;
		/* the sleep-2 replay wrote the reset select to the wrong page */
		if (!(drop_dphy && seq[i].st == E9810_ST_DPHY_RST))
			ready |= seq[i].gives;
		if (seq[i].st == E9810_ST_OFF_ISO)
			ready &= ~(E9810_RDY_ISO | E9810_RDY_LINK | E9810_RDY_HS);
		if (seq[i].st == E9810_ST_OFF_SYSMMU)
			ready &= ~E9810_RDY_MMU;
		if (seq[i].st == E9810_ST_OFF_CLK)
			ready &= ~E9810_RDY_CLK;
		if (seq[i].st == E9810_ST_PD_OFF)
			ready = 0;
	}
	return -1;
}

/*
 * The dp_unwind() filter: every undo it runs is allowed by what is ready.
 * Returns the violations; @old = the sleep-3/R1 unwind (DSIM stop allowed
 * with PD+CLK only), which must be caught (Sol R2-S4).
 */
static int s3_unwind_bad(unsigned int done, unsigned int ready, int domain_level, int old)
{
	unsigned int u = e9810_dp_unwind(done, domain_level, !!(ready & E9810_RDY_PD));
	int bad = 0;

	if (!e9810_dp_step_ok(E9810_ST_OFF_DECON, ready))
		u &= ~(E9810_UNDO_TRIG | E9810_UNDO_DECON | E9810_UNDO_DSIM);
	if (!e9810_dp_step_ok(E9810_ST_OFF_PANEL, ready))
		u &= ~E9810_UNDO_PANEL;
	if (!old && !e9810_dp_step_ok(E9810_ST_OFF_DSIM, ready))
		u &= ~E9810_UNDO_DSIM;
	bad += (u & (E9810_UNDO_DECON | E9810_UNDO_TRIG)) &&
	       !e9810_dp_step_ok(E9810_ST_OFF_DECON, ready);
	/* a DSIM stop writes the link and polls DPHY_STATUS: reset select + isolation first */
	bad += (u & E9810_UNDO_DSIM) &&
	       (ready & E9810_RDY_PHY) != E9810_RDY_PHY;
	bad += (u & E9810_UNDO_PANEL) && !e9810_dp_step_ok(E9810_ST_OFF_PANEL, ready);
	/* domain level, powered: the PHY always isolated (PMU) */
	bad += domain_level && (ready & E9810_RDY_PD) && !(u & E9810_UNDO_PHY);
	if (u & E9810_UNDO_DOMAIN) {
		if (ready & E9810_RDY_MMU)	/* full off: DMA idle, SysMMU, clock, pd */
			bad += !(e9810_dp_step_ok(E9810_ST_OFF_DMA, ready) &&
				 e9810_dp_step_ok(E9810_ST_OFF_SYSMMU, ready) &&
				 e9810_dp_step_ok(E9810_ST_PD_OFF, ready));
		else				/* raw off: pd only */
			bad += !e9810_dp_step_ok(E9810_ST_PD_OFF, ready);
	}
	return bad;
}

static void s3_unwind_check(unsigned int done, unsigned int ready, int domain_level)
{
	CHECK(!s3_unwind_bad(done, ready, domain_level, 0),
	      "unwind touches a block that is not ready (done %#x ready %#x)", done, ready);
}

/*
 * A screen on that fails at step index @fail_at (its readback); @old: the
 * sleep-3/R1 order (E9810_DP_DSIM set before dp_dsim_init(), i.e. at the
 * reset select). Returns the unwind violations.
 */
static int s3_fail_at(int fail_at, int old)
{
	int i, n_on = sizeof(s3_on) / sizeof(s3_on[0]);
	unsigned int ready = 0, done = 0;

	for (i = 0; i < n_on; i++) {
		if (s3_on[i].st == E9810_ST_SYSMMU)
			done |= E9810_DP_DOMAIN | E9810_DP_TE;
		if (s3_on[i].st == (old ? E9810_ST_DPHY_RST : E9810_ST_DSIM_RST))
			done |= E9810_DP_DSIM;
		if (i == fail_at)
			break;
		ready |= s3_on[i].gives;
	}
	return s3_unwind_bad(done, ready, 1, old);
}

static void run_sleep3(void)
{
	int i, k, n_on = sizeof(s3_on) / sizeof(s3_on[0]);
	unsigned int st;

	/* the kernel order meets every prerequisite, on and off */
	CHECK(s3_walk(s3_on, n_on, 0, 0) == -1, "sleep-3 screen-on order breaks a prerequisite at %d",
	      s3_walk(s3_on, n_on, 0, 0));
	CHECK(s3_walk(s3_off, sizeof(s3_off) / sizeof(s3_off[0]), E9810_RDY_ALL, 0) == -1,
	      "sleep-3 screen-off order breaks a prerequisite");
	/* the eff2-r2-hw1 hang: without the confirmed reset select, the DPHY step is refused */
	i = s3_walk(s3_on, n_on, 0, 1);
	CHECK(i >= 0, "sleep-2 order (no DPHY reset select) not caught");
	CHECK(i >= 0 && (s3_on[i].st == E9810_ST_PHY_ISO || s3_on[i].st == E9810_ST_DSIM_RST ||
			 s3_on[i].st == E9810_ST_DPHY_CFG),
	      "sleep-2 order: refusal not at the first DPHY-dependent step");
	/* a SysMMU or DECON step before the clock: refused */
	CHECK(!e9810_dp_step_ok(E9810_ST_SYSMMU, E9810_RDY_PD) &&
	      !e9810_dp_step_ok(E9810_ST_DECON_INIT, E9810_RDY_PD) &&
	      !e9810_dp_step_ok(E9810_ST_DPHY_CFG, E9810_RDY_BLK | E9810_RDY_ISO) &&
	      !e9810_dp_step_ok(E9810_ST_PANEL_INIT, E9810_RDY_PHY | E9810_RDY_LINK),
	      "a step before its block");
	for (st = 0; st < E9810_ST_MAX; st++)
		CHECK(e9810_dp_step_name(st)[0] != '?', "step %u has no name", st);

	/* random confirmation failures: the walk stops, the unwind stays inside */
	for (k = 0; k < 20000; k++) {
		unsigned int ready = 0, done = 0;

		for (i = 0; i < n_on; i++) {
			CHECK(e9810_dp_step_ok(s3_on[i].st, ready), "step %s run unready",
			      e9810_dp_step_name(s3_on[i].st));
			if (s3_on[i].st == E9810_ST_SYSMMU)
				done |= E9810_DP_DOMAIN | E9810_DP_TE;
			if (s3_on[i].st == E9810_ST_DSIM_RST)	/* R2: first DSIM access */
				done |= E9810_DP_DSIM;
			if (s3_on[i].st == E9810_ST_PANEL_INIT)
				done |= E9810_DP_PANEL;
			if (s3_on[i].st == E9810_ST_DECON_START)
				done |= E9810_DP_DECON;
			if (s3_on[i].st == E9810_ST_DISPLAY_ON)
				done |= E9810_DP_LIT;
			if (rnd(100) < 8)
				break;	/* this readback failed: fail + unwind */
			ready |= s3_on[i].gives;
		}
		if (i < n_on)
			s3_unwind_check(done, ready, 1);
	}

	/*
	 * Sol R2-S4: the reset select or the isolation release not read back:
	 * no DSIM stop, the PHY isolated (PMU), the domain off; and the old
	 * order (DSIM bit before dp_dsim_init(), DSIM stop on PD+CLK) caught
	 */
	{
		int i_rst = -1, i_iso = -1, any_old = 0, any_new = 0;
		unsigned int u;

		for (i = 0; i < n_on; i++) {
			if (s3_on[i].st == E9810_ST_DPHY_RST)
				i_rst = i;
			if (s3_on[i].st == E9810_ST_PHY_ISO)
				i_iso = i;
		}
		CHECK(i_rst >= 0 && i_iso > i_rst, "reset select / isolation steps");
		CHECK(!s3_fail_at(i_rst, 0), "reset select failure: unwind outside the ready blocks");
		CHECK(!s3_fail_at(i_iso, 0), "isolation failure: unwind outside the ready blocks");
		CHECK(s3_fail_at(i_rst, 1) > 0, "mutant: old order at a reset select failure not caught");
		CHECK(s3_fail_at(i_iso, 1) > 0, "mutant: old order at an isolation failure not caught");
		/* what the new unwind does there: PHY isolated, domain off, no DSIM */
		u = e9810_dp_unwind(E9810_DP_DOMAIN | E9810_DP_TE, 1, 1);
		CHECK((u & E9810_UNDO_PHY) && (u & E9810_UNDO_DOMAIN) && !(u & E9810_UNDO_DSIM),
		      "reset select failure: PMU isolation + domain off, no DSIM stop");
		/* every failure point: the new order is clean, the old one is caught somewhere */
		for (i = 0; i < n_on; i++) {
			any_new += s3_fail_at(i, 0);
			any_old += s3_fail_at(i, 1);
		}
		CHECK(any_new == 0, "new order: %d unwind violations over the failure points", any_new);
		CHECK(any_old > 0, "mutant: old order clean over every failure point");
		/* the screen off / retry teardown: DSIM stop only with the PHY confirmed */
		CHECK(!e9810_dp_step_ok(E9810_ST_OFF_DSIM, E9810_RDY_BLK | E9810_RDY_MMU) &&
		      !e9810_dp_step_ok(E9810_ST_OFF_DSIM, E9810_RDY_BLK | E9810_RDY_MMU | E9810_RDY_DPHY) &&
		      e9810_dp_step_ok(E9810_ST_OFF_DSIM, E9810_RDY_PHY),
		      "off-dsim needs the reset select and the isolation release");
	}
}

/*
 * ---- sleep-3 R1-R3: readiness against the hardware, faults across retries ----
 *
 * Mirror of dpu_power.c dp_off() / dp_on() / dp_unwind() / dp_domain() /
 * dp_domain_down_raw() / dp_recover_clk() / dp_phy_isolate() /
 * dp_dsim_stop() at the domain level. The hardware (power, CMU_DPU user
 * mux, SysMMUs, SYSREG DPHY reset select, PMU PHY isolation, DSIM link, HS
 * clock, our aclk reference, the clock fence, the register gate) is tracked
 * apart from what the code has confirmed (ready). Faults kept between
 * calls: cal_pd_control(off) leaving the domain on, or failing yet powering
 * it off; cal_pd_control(on) failing; the user mux, a SysMMU restore, the
 * reset select or the isolation release not reading back; the link (PLL /
 * LP-11) and the panel init failing late; the domain powered off behind
 * the driver's back (found at the next screen off).
 *
 * Sol R3-S4: at every step and after every call, no readiness bit claims a
 * state the hardware is not in (PD, CLK + one aclk reference, MMU, DPHY,
 * ISO, LINK, HS); no BLK_DPU access without power and the clock; no DSIM
 * access (link writes, DPHY_STATUS polls) without the reset select set and
 * the isolation released; the register gate open only with power + clock;
 * the fence lifted only on a powered domain and never across a readback.
 * Mutants that must be caught: 1 the sleep-3 failed-domain-off path, 2 the
 * sleep-3 dp_off() entry, 3 the R2 unwind (DSIM stop and isolation do not
 * clear LINK/HS/ISO), 4 no settle after a failed but effective power-off,
 * 5 the R2 dp_dsim_init() (DPHY/ISO confirmations of an earlier attempt kept
 * when a retried screen on redoes the sequence; found by this model).
 */
enum { R1_ON, R1_OFF, R1_FAILED };

struct r1 {
	/* hardware */
	int powered, clk_hw, mmu_hw, rst_hw, iso_rel, link_hw, hs_hw;
	int held, refs, fenced, gate_open;
	/* driver */
	int state;
	unsigned int ready;
	/* faults */
	int pd_off_broken, pd_off_lies, pd_on_broken, clk_broken, mmu_broken;
	int rst_broken, iso_broken, link_broken, late_broken;
	int mutant, bad;
	unsigned int blk, dsim, recovers, raw_offs;
};

static void r1_viol(struct r1 *s, const char *what)
{
	s->bad++;
	if (!s->mutant)
		CHECK(0, "R3-S4 model: %s (ready %#x)", what, s->ready);
}

static void r1_inv(struct r1 *s)
{
	if (s->gate_open && (!s->powered || !s->clk_hw))
		r1_viol(s, "register gate open without power + clock");
	if (!s->fenced && !s->powered)
		r1_viol(s, "clock fence lifted on an unpowered domain");
	if (s->refs != s->held || s->refs > 1)
		r1_viol(s, "aclk references unbalanced");
	if ((s->ready & E9810_RDY_PD) && !s->powered)
		r1_viol(s, "PD claimed, domain off");
	if ((s->ready & E9810_RDY_CLK) && (!s->held || !s->clk_hw || !s->powered))
		r1_viol(s, "CLK claimed, clock not on / not held");
	if ((s->ready & E9810_RDY_MMU) && !s->mmu_hw)
		r1_viol(s, "MMU claimed, SysMMU not programmed");
	if ((s->ready & E9810_RDY_DPHY) && (!s->rst_hw || !s->powered))
		r1_viol(s, "DPHY claimed, reset select not set");
	if ((s->ready & E9810_RDY_ISO) && !s->iso_rel)
		r1_viol(s, "ISO claimed, PHY isolated");
	if ((s->ready & E9810_RDY_LINK) && !s->link_hw)
		r1_viol(s, "LINK claimed, link down");
	if ((s->ready & E9810_RDY_HS) && !s->hs_hw)
		r1_viol(s, "HS claimed, HS clock off");
}

/* dp_step(): the invariant at every step, then the readiness gate */
static int r1_step(struct r1 *s, unsigned int st)
{
	r1_inv(s);
	return e9810_dp_step_ok(st, s->ready) ? 0 : -1;
}

/* any BLK_DPU register access */
static void r1_blk(struct r1 *s, const char *what)
{
	s->blk++;
	if (!s->powered || !s->clk_hw)
		r1_viol(s, what);
}

/* any DSIM access: link writes, DPHY_STATUS polls, DSI commands */
static void r1_dsim_access(struct r1 *s, const char *what)
{
	s->dsim++;
	r1_blk(s, what);
	if (!s->rst_hw || !s->iso_rel)
		r1_viol(s, "DSIM access with the DPHY in reset / the PHY isolated");
}

static void r1_hw_off(struct r1 *s)
{
	s->powered = s->clk_hw = s->mmu_hw = s->rst_hw = s->link_hw = s->hs_hw = 0;
	/* the PMU isolation register is always-on: it keeps its value */
}

/* dp_clk_put() */
static void r1_clk_put(struct r1 *s)
{
	if (s->held) {
		s->held = 0;
		s->refs--;
		s->clk_hw = 0;		/* user mux -> OSC (recorded while fenced) */
	}
	s->ready &= ~E9810_RDY_CLK;
}

/* dp_clk_on(): our reference (reused if held), user-mux readback */
static int r1_clk_on(struct r1 *s)
{
	if (s->fenced || !s->powered)
		r1_viol(s, "aclk readback while fenced / unpowered");
	if (!s->held) {
		s->held = 1;
		s->refs++;
	}
	s->clk_hw = !s->clk_broken;
	if (s->clk_broken) {
		r1_clk_put(s);
		return -1;
	}
	return 0;
}

static int r1_recover(struct r1 *s)
{
	if (s->ready & E9810_RDY_CLK)
		return 0;
	if (r1_step(s, E9810_ST_RECOVER_CLK))
		return -1;
	s->recovers++;
	s->fenced = 0;
	if (r1_clk_on(s)) {
		s->fenced = 1;
		s->gate_open = 0;
		return -1;
	}
	s->ready |= E9810_RDY_CLK;
	s->gate_open = 1;
	return 0;
}

/* dp_pd_off_settle() */
static void r1_settle(struct r1 *s)
{
	if (s->mutant != 4 && !s->powered)
		s->ready = 0;
}

static int r1_pd_off(struct r1 *s)
{
	if (r1_step(s, E9810_ST_PD_OFF))
		return -1;
	if (s->pd_off_broken)
		return -1;		/* still on */
	r1_hw_off(s);
	if (s->pd_off_lies)
		return -1;		/* error, yet off */
	s->ready = 0;
	return 0;
}

static int r1_down_raw(struct r1 *s)
{
	int r;

	s->raw_offs++;
	r1_clk_put(s);
	s->gate_open = 0;
	s->fenced = 1;
	r = r1_pd_off(s);
	r1_settle(s);
	return r;
}

static void r1_mmu_restore(struct r1 *s)
{
	r1_blk(s, "SysMMU restore");
	if (!s->mmu_broken) {
		s->mmu_hw = 1;
		s->ready |= E9810_RDY_MMU;
	}
}

static int r1_domain_off(struct r1 *s)
{
	if (r1_step(s, E9810_ST_OFF_DMA))
		return -1;
	r1_blk(s, "DMA idle check");
	r1_blk(s, "SysMMU off");
	s->mmu_hw = 0;
	s->ready &= ~E9810_RDY_MMU;
	r1_clk_put(s);
	s->gate_open = 0;
	s->fenced = 1;
	if (!r1_pd_off(s))
		return 0;
	if (s->powered) {
		if (s->mutant == 1) {		/* sleep-3: gate + SysMMU whatever the clock */
			s->fenced = 0;
			if (!r1_clk_on(s))
				s->ready |= E9810_RDY_CLK;
			s->gate_open = 1;
			r1_mmu_restore(s);
		} else if (!r1_recover(s)) {
			if (!r1_step(s, E9810_ST_SYSMMU))
				r1_mmu_restore(s);
		}
	}
	r1_settle(s);
	return -1;
}

static int r1_domain_on(struct r1 *s)
{
	if (s->pd_on_broken)
		return -1;			/* still off, fenced */
	s->powered = 1;
	s->ready = E9810_RDY_PD;
	s->fenced = 0;
	if (r1_clk_on(s)) {
		r1_down_raw(s);
		return -1;
	}
	s->ready |= E9810_RDY_CLK;
	s->gate_open = 1;
	if (!r1_step(s, E9810_ST_SYSMMU))
		r1_mmu_restore(s);
	if (!(s->ready & E9810_RDY_MMU)) {
		r1_domain_off(s);
		return -1;
	}
	return 0;
}

/* dp_phy_isolate() (@clear 0: the R2 unwind) */
static void r1_isolate(struct r1 *s, int clear)
{
	r1_step(s, E9810_ST_OFF_ISO);
	s->iso_rel = 0;
	if (clear)
		s->ready &= ~(E9810_RDY_ISO | E9810_RDY_LINK | E9810_RDY_HS);
}

/* dp_dsim_stop() (@clear 0: the R2 code) */
static void r1_dsim_stop(struct r1 *s, int clear)
{
	if (clear)
		s->ready &= ~(E9810_RDY_LINK | E9810_RDY_HS);
	r1_dsim_access(s, "DSIM stop");
	s->link_hw = s->hs_hw = 0;
}

/* dp_unwind() */
static void r1_unwind(struct r1 *s, unsigned int done)
{
	unsigned int u = e9810_dp_unwind(done, 1, s->powered);
	int clear = s->mutant != 3;

	if (!e9810_dp_step_ok(E9810_ST_OFF_DECON, s->ready))
		u &= ~(E9810_UNDO_TRIG | E9810_UNDO_DECON | E9810_UNDO_DSIM);
	if (!e9810_dp_step_ok(E9810_ST_OFF_PANEL, s->ready))
		u &= ~E9810_UNDO_PANEL;
	if (!e9810_dp_step_ok(E9810_ST_OFF_DSIM, s->ready))
		u &= ~E9810_UNDO_DSIM;
	if (u & (E9810_UNDO_TRIG | E9810_UNDO_DECON))
		r1_blk(s, "unwind DECON");
	if (u & E9810_UNDO_PANEL)
		r1_dsim_access(s, "unwind panel off");
	if (u & E9810_UNDO_DSIM)
		r1_dsim_stop(s, clear);
	if (u & E9810_UNDO_PHY)
		r1_isolate(s, clear);
	if (u & E9810_UNDO_DOMAIN) {
		if (s->ready & E9810_RDY_MMU)
			r1_domain_off(s);
		else
			r1_down_raw(s);
	}
}

static int r1_off(struct r1 *s)
{
	int r;

	if (s->state == R1_OFF)
		return 0;
	if (!s->powered) {		/* found off: nothing ready, readers out */
		s->gate_open = 0;
		s->fenced = 1;		/* exynos9810_clk_pd_fence_lost() */
		s->ready = 0;
		s->state = R1_OFF;
		return 0;
	}
	s->ready = e9810_dp_off_ready(s->state == R1_ON, 1, s->ready);
	if (s->mutant != 2 && !(s->ready & E9810_RDY_CLK) && r1_recover(s)) {
		r1_isolate(s, 1);
		r = r1_down_raw(s);
		s->state = r ? R1_FAILED : R1_OFF;
		return r;
	}
	r1_blk(s, "trigger mask");		/* dpu_hw_trigger(d, false) */
	if (!r1_step(s, E9810_ST_OFF_DECON))
		r1_blk(s, "DECON stop");
	if (s->state == R1_ON && !r1_step(s, E9810_ST_OFF_PANEL))
		r1_dsim_access(s, "panel off");
	if (!r1_step(s, E9810_ST_OFF_DSIM))	/* the R2-S4 guard */
		r1_dsim_stop(s, 1);
	r1_isolate(s, 1);
	r = (s->ready & E9810_RDY_MMU) ? r1_domain_off(s) : r1_down_raw(s);
	s->state = r ? R1_FAILED : R1_OFF;
	return r;
}

static int r1_on(struct r1 *s)
{
	unsigned int done = 0;

	if (s->state == R1_ON)
		return 0;
	if (!s->powered) {
		if (r1_domain_on(s))
			goto fail;
	} else if (!(s->ready & E9810_RDY_MMU)) {
		goto fail;		/* found on without confirmed blocks */
	}
	done |= E9810_DP_DOMAIN | E9810_DP_TE;
	/* dp_dsim_init() */
	if (r1_step(s, E9810_ST_DPHY_RST))
		goto fail;
	r1_blk(s, "reset select (SYSREG)");
	/* R3: earlier confirmations void once the sequence is redone (mutant 5: kept) */
	if (s->mutant != 5)
		s->ready &= ~(E9810_RDY_DPHY | E9810_RDY_ISO | E9810_RDY_LINK | E9810_RDY_HS);
	s->rst_hw = s->rst_broken ? (int)rnd(2) : 1;
	if (s->rst_broken)
		goto fail;
	s->ready |= E9810_RDY_DPHY;
	if (r1_step(s, E9810_ST_PHY_ISO))
		goto fail;
	s->iso_rel = s->iso_broken ? (int)rnd(2) : 1;	/* released, maybe */
	if (s->iso_broken)
		goto fail;
	s->ready |= E9810_RDY_ISO;
	if (r1_step(s, E9810_ST_DSIM_RST))
		goto fail;
	done |= E9810_DP_DSIM;
	r1_dsim_access(s, "DSIM reset / DPHY / PLL / config");
	if (s->link_broken)
		goto fail;
	s->link_hw = 1;
	s->ready |= E9810_RDY_LINK;
	if (r1_step(s, E9810_ST_DECON_INIT) || r1_step(s, E9810_ST_WINDOWS))
		goto fail;
	r1_blk(s, "DECON init / windows");
	if (r1_step(s, E9810_ST_HS))
		goto fail;
	r1_dsim_access(s, "HS clock");
	s->hs_hw = 1;
	s->ready |= E9810_RDY_HS;
	if (r1_step(s, E9810_ST_PANEL_INIT))
		goto fail;
	done |= E9810_DP_PANEL;
	r1_dsim_access(s, "panel init");
	if (s->late_broken)
		goto fail;
	if (r1_step(s, E9810_ST_DECON_START))
		goto fail;
	done |= E9810_DP_DECON;
	r1_blk(s, "DECON start");
	done |= E9810_DP_LIT;
	r1_dsim_access(s, "display on");
	s->state = R1_ON;
	return 0;
fail:
	r1_unwind(s, done);
	s->state = R1_FAILED;
	return -1;
}

/* the domain powered off behind the driver's back, found at the next screen off */
static void r1_ext_off(struct r1 *s)
{
	if (!s->powered || s->state == R1_OFF)
		return;
	r1_hw_off(s);
	r1_off(s);
}

static void r1_init(struct r1 *s, int mutant)
{
	memset(s, 0, sizeof(*s));
	/* SBoot: on and scanning; probe took aclk */
	s->powered = s->clk_hw = s->mmu_hw = s->rst_hw = s->iso_rel = s->link_hw = s->hs_hw = 1;
	s->held = s->refs = 1;
	s->gate_open = 1;
	s->state = R1_ON;
	s->ready = E9810_RDY_ALL;
	s->mutant = mutant;
}

static void r1_faults(struct r1 *s, int on)
{
	s->pd_off_broken = on && rnd(100) < 20;
	s->pd_off_lies = on && !s->pd_off_broken && rnd(100) < 8;
	s->pd_on_broken = on && rnd(100) < 5;
	s->clk_broken = on && rnd(100) < 20;
	s->mmu_broken = on && rnd(100) < 8;
	s->rst_broken = on && rnd(100) < 10;
	s->iso_broken = on && rnd(100) < 10;
	s->link_broken = on && rnd(100) < 8;
	s->late_broken = on && rnd(100) < 10;
}

static int r1_random(int mutant, unsigned int runs)
{
	struct r1 s;
	unsigned int k, i;
	int bad = 0;

	for (k = 0; k < runs; k++) {
		r1_init(&s, mutant);
		for (i = 0; i < 60; i++) {
			r1_faults(&s, 1);
			switch (rnd(9)) {
			case 0:
				r1_ext_off(&s);
				break;
			case 1: case 2: case 3: case 4:
				r1_off(&s);
				break;
			default:
				r1_on(&s);
				break;
			}
			r1_inv(&s);
		}
		/* faults gone: the retry cycle (dp_retry_work: off, then on) works */
		r1_faults(&s, 0);
		r1_off(&s);
		r1_inv(&s);
		r1_on(&s);
		r1_inv(&s);
		if (!mutant)
			CHECK(s.state == R1_ON && s.powered && s.ready == E9810_RDY_ALL &&
			      s.refs == 1 && s.held,
			      "R3 model: no working screen after the faults stopped (state %d ready %#x refs %d)",
			      s.state, s.ready, s.refs);
		bad += s.bad;
	}
	return bad;
}

/* Sol R3-S4: a late screen-on failure, a failed teardown, the retried off */
static int r1_case_late(int mutant, unsigned int *retry_dsim)
{
	struct r1 s;

	r1_init(&s, mutant);
	r1_off(&s);			/* a domain-level screen off */
	r1_inv(&s);
	s.late_broken = 1;		/* panel init fails after HS */
	s.pd_off_broken = 1;		/* and the teardown's domain off fails */
	r1_on(&s);			/* unwind: DSIM stop, PHY isolated, domain off fails */
	r1_inv(&s);
	s.late_broken = 0;
	s.dsim = 0;
	r1_off(&s);			/* the retry, clock still there: domain off fails again */
	r1_inv(&s);
	s.pd_off_broken = 0;
	r1_off(&s);			/* the next retry */
	r1_inv(&s);
	*retry_dsim = s.dsim;
	if (!mutant)
		CHECK(!s.powered && s.state == R1_OFF && !s.refs,
		      "late failure: domain off after the retries, aclk balanced");
	return s.bad;
}

static void run_sleep3_r1(void)
{
	struct r1 s;
	unsigned int n;

	CHECK(e9810_dp_step_needs(E9810_ST_RECOVER_CLK) == E9810_RDY_PD &&
	      !e9810_dp_step_final(E9810_ST_RECOVER_CLK),
	      "recover-clk needs the domain only, not a final marker");
	CHECK(e9810_dp_off_ready(1, 1, 0) == E9810_RDY_ALL &&
	      e9810_dp_off_ready(0, 0, 0) == E9810_RDY_ALL &&
	      e9810_dp_off_ready(0, 1, 0) == E9810_RDY_PD &&
	      e9810_dp_off_ready(0, 1, E9810_RDY_CLK) == E9810_RDY_BLK,
	      "dp_off() entry readiness");

	/* A: domain off fails and the clock is gone: fenced, gated, SysMMUs left off */
	r1_init(&s, 0);
	s.pd_off_broken = s.clk_broken = 1;
	CHECK(r1_off(&s) && s.powered &&
	      (s.ready & (E9810_RDY_BLK | E9810_RDY_MMU)) == E9810_RDY_PD && !s.gate_open &&
	      s.fenced && !s.mmu_hw && !s.refs, "A: failed domain off, clock failed");
	r1_inv(&s);
	/* the retry's screen off: still no clock, the domain goes down raw, no access */
	s.pd_off_broken = 0;
	s.blk = 0;
	CHECK(!r1_off(&s) && !s.powered && !s.blk, "A: raw domain off without BLK_DPU access");
	r1_inv(&s);
	s.clk_broken = 0;
	CHECK(!r1_on(&s) && s.state == R1_ON, "A: screen on after the recovery");
	r1_inv(&s);

	/* B: the clock comes back at the retry: confirmed first, then the off */
	r1_init(&s, 0);
	s.pd_off_broken = s.clk_broken = 1;
	r1_off(&s);
	s.pd_off_broken = s.clk_broken = 0;
	s.recovers = 0;
	CHECK(!r1_off(&s) && !s.powered && s.recovers == 1 && !s.refs,
	      "B: clock recovered before the DECON access, domain off, aclk balanced");
	r1_inv(&s);

	/* C: domain off fails with the clock fine: back to a translating DPU */
	r1_init(&s, 0);
	s.pd_off_broken = 1;
	CHECK(r1_off(&s) && (s.ready & E9810_RDY_BLK) == E9810_RDY_BLK &&
	      (s.ready & E9810_RDY_MMU) && s.gate_open && s.mmu_hw,
	      "C: failed domain off, clock and SysMMUs back");
	r1_inv(&s);
	s.pd_off_broken = 0;
	CHECK(!r1_off(&s) && !s.powered, "C: full domain off at the retry");
	r1_inv(&s);

	/* D: a failed domain on (clock) whose raw off fails: fenced, gated */
	r1_init(&s, 0);
	r1_off(&s);
	s.clk_broken = s.pd_off_broken = 1;
	CHECK(r1_on(&s) && s.powered && !s.gate_open && s.fenced && !(s.ready & E9810_RDY_CLK),
	      "D: failed domain on + raw off: fenced, gated");
	r1_inv(&s);
	s.blk = 0;
	s.pd_off_broken = 0;
	CHECK(!r1_off(&s) && !s.powered && !s.blk, "D: raw off, no access");
	r1_inv(&s);

	/* E (Sol R3-S4): late failure, failed teardown, retried off: no DSIM access */
	CHECK(!r1_case_late(0, &n) && n == 0, "E: the retried off touched the DSIM (%u)", n);
	CHECK(r1_case_late(3, &n) > 0 && n > 0, "mutant 3 (no clear after the unwind) not caught");

	/* F: cal_pd_control fails yet powers off: nothing claimed */
	r1_init(&s, 0);
	s.pd_off_lies = 1;
	CHECK(r1_off(&s) && !s.powered && s.ready == 0, "F: failed but effective power-off");
	r1_inv(&s);
	s.pd_off_lies = 0;
	CHECK(!r1_off(&s) && !r1_on(&s) && s.state == R1_ON && s.refs == 1, "F: recovered");
	r1_inv(&s);
	r1_init(&s, 4);
	s.pd_off_lies = 1;
	r1_off(&s);
	r1_inv(&s);
	CHECK(s.bad > 0, "mutant 4 (no settle) not caught");

	/* G: found off with aclk held: the reference is reused, never doubled */
	r1_init(&s, 0);
	r1_ext_off(&s);
	CHECK(s.state == R1_OFF && !s.ready && !s.gate_open && s.held && s.refs == 1,
	      "G: found off, reference kept");
	r1_inv(&s);
	CHECK(!r1_on(&s) && s.refs == 1 && s.ready == E9810_RDY_ALL, "G: reference reused");
	r1_inv(&s);

	/* H: reset select / isolation not read back: no DSIM access, isolated, off */
	for (n = 0; n < 2; n++) {
		r1_init(&s, 0);
		r1_off(&s);
		s.rst_broken = !n;
		s.iso_broken = n;
		s.dsim = 0;
		CHECK(r1_on(&s) && !s.dsim && !s.iso_rel && !s.powered,
		      "H: %s failure: no DSIM access, PHY isolated, domain off",
		      n ? "isolation" : "reset select");
		r1_inv(&s);
	}

	/* random faults; the earlier code (mutants) must be caught */
	CHECK(r1_random(0, 4000) == 0, "R3 model: violations with random faults");
	CHECK(r1_random(1, 3000) > 0, "mutant 1 (sleep-3 failed domain off path) not caught");
	CHECK(r1_random(2, 3000) > 0, "mutant 2 (sleep-3 dp_off entry) not caught");
	CHECK(r1_random(3, 3000) > 0, "mutant 3 (R2 unwind without the clears) not caught");
	CHECK(r1_random(4, 3000) > 0, "mutant 4 (no settle after a power-off) not caught");
	CHECK(r1_random(5, 3000) > 0, "mutant 5 (stale DPHY/ISO across a retried screen on) not caught");
}

int main(void)
{
	unsigned int seed, done;

	/* the unwind plan for every set of completed steps */
	for (done = 0; done < 64; done++) {
		unsigned int u = e9810_dp_unwind(done, 1, 1);

		CHECK(u & E9810_UNDO_DOMAIN, "domain level: unwind %#x leaves the domain on", done);
		CHECK(!(done & E9810_DP_LIT) || (u & E9810_UNDO_PANEL), "lit panel not put to sleep");
		CHECK(!(done & E9810_DP_DSIM) || (u & E9810_UNDO_PHY), "PHY not isolated");
		CHECK(e9810_dp_unwind(done, 1, 0) == 0, "unpowered: nothing touched");
	}
	CHECK(e9810_dp_off_gate(0, 0) && !e9810_dp_off_gate(1, 0) && !e9810_dp_off_gate(0, 1),
	      "first-off calibration gate");
	CHECK(e9810_dp_retry_needed(1, 0, 1, 1) && !e9810_dp_retry_needed(1, 0, 1, 0) &&
	      e9810_dp_retry_needed(0, 1, 1, 0) && e9810_dp_retry_needed(1, 0, 0, 0),
	      "retry needed");
	CHECK(e9810_dp_suspend_abort(1, 0, 0, 1) && e9810_dp_suspend_abort(1, 1, 9, 1) &&
	      e9810_dp_suspend_abort(0, 1, 0, 1) && e9810_dp_suspend_abort(0, 1, 1, 1) &&
	      !e9810_dp_suspend_abort(0, 1, E9810_DP_STUCK_REFUSALS, 1) &&
	      e9810_dp_suspend_abort(0, 1, E9810_DP_STUCK_REFUSALS, 0) &&
	      !e9810_dp_suspend_abort(0, 0, 0, 0), "suspend abort (R4 bound: s2idle only)");
	CHECK(E9810_DP_STUCK_REFUSALS == 2 && !e9810_dp_fallback(1) && e9810_dp_fallback(2),
	      "R4 bound");
	CHECK(e9810_dp_hold_suspend(1, 0, 0) && e9810_dp_hold_suspend(0, 1, 0) &&
	      !e9810_dp_hold_suspend(0, 0, 0) && !e9810_dp_hold_suspend(0, 1, 1) &&
	      e9810_dp_hold_suspend(1, 1, 1),
	      "wakeup source hold (R4: released in the fallback, not for a calibration)");
	CHECK(!e9810_dp_commit_ok(0, 1) && !e9810_dp_commit_ok(1, 0) && e9810_dp_commit_ok(1, 1),
	      "commit gate");
	CHECK(e9810_dp_retry_ms(0) == 1000 && e9810_dp_retry_ms(3) == 64000 &&
	      e9810_dp_retry_ms(9) == 300000, "retry schedule");
	CHECK(e9810_pb_hw_level(0, 1, 30000, 20000, 44700, 44700) == 44700 &&
	      e9810_pb_hw_level(1, 0, 30000, 20000, 44700, 44700) == 44700 &&
	      e9810_pb_hw_level(1, 1, 100, 20000, 44700, 44700) == 20000 &&
	      e9810_pb_hw_level(1, 1, 30000, 20000, 44700, 44700) == 30000, "brightness level");
	CHECK(e9810_pb_wait(5, 0, 20) == 15 && e9810_pb_wait(25, 0, 20) == 0 &&
	      e9810_pb_wait(3, (unsigned long)-10, 20) == 7, "rate wait (wrap)");

	run_sleep3();	/* sleep-3: step order vs. prerequisites */
	run_sleep3_r1();	/* sleep-3 R1: clock recovery on a powered domain */
	for (seed = 1; seed <= 40; seed++) {
		run_display(1, seed);
		run_display(0, seed);
		run_fallback(seed);	/* sleep-3 R4: bounded refusal, then s2idle */
		run_brightness(seed);
		run_touch(seed);
	}
	for (seed = 0; seed < 2; seed++)
		printf("display model (%s level, 40 runs): %d screen on, %d screen off, %d unwinds, %d refused first offs, %d DMA-busy refusals, %d suspend aborts, %d suspends held off, %d calibration retries\n",
		       seed ? "domain" : "panel", tot[seed][0], tot[seed][1], tot[seed][2],
		       tot[seed][3], tot[seed][4], tot[seed][5], tot[seed][6], tot[seed][7]);
	printf("display-model-test: %d checks, %d failures\n", checks, fails);
	return fails != 0;
}
