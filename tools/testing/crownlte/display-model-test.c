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
	if (chance(3, p->inject)) {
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
	h->dma = h->decon || (chance(3, p->inject) && chance(50, 1));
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
	if (p->calib_pending || p->dma_busy)
		p->ws_until = p->retry_at + 200;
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
static int sysmmu_sys_suspend(struct dp *p)
{
	if (!p->domain_level || !p->h.domain || !p->h.mmu)
		return 0;		/* domain off: mpd_off, registers skipped */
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

static void run_display(int domain_level, unsigned int seed)
{
	struct dp p;
	int i, s, suspended_on;
	unsigned int id = 0;

	memset(&p, 0, sizeof(p));
	rng = seed;
	p.domain_level = domain_level;
	p.h = (struct hw){ 1, 0, 1, 1, 1, 1, 1, 1, 1 };
	p.state = ON;
	p.want_on = 1;
	p.inject = 1;
	for (i = 0; i < 4000; i++) {
		p.now += rnd(800);
		/* the retry work fires at its deadline */
		if (p.retry_armed && p.now >= p.retry_at)
			dp_retry(&p);
		switch (rnd(7)) {
		case 0:
			p.want_on = 0;
			dp_off(&p);
			dp_schedule(&p);
			break;
		case 1:
			p.want_on = 1;
			if (p.state == FAILED)
				dp_off(&p);	/* dpu_power_set(): down first */
			dp_on(&p);
			dp_schedule(&p);
			break;
		case 2:
		case 5:		/* system suspend attempts (Android / autosleep) */
			if (p.now < p.ws_until) {
				p.suspends_blocked++;	/* R3-S5: wakeup source held */
				break;
			}
			suspended_on = p.want_on;
			s = p.state != OFF ? dp_off(&p) : 0;
			if (e9810_dp_suspend_abort(s == -11, p.dma_busy && p.h.domain)) {
				unsigned long at = p.retry_at;
				int armed = p.retry_armed;

				p.suspend_aborts++;
				p.aborts_since_retry++;
				dp_schedule(&p);
				/* R3-S5: the backoff deadline survives the attempt */
				CHECK(!armed || p.retry_at == at, "suspend attempt moved the retry deadline");
				CHECK(p.aborts_since_retry <= 1,
				      "suspend spinning before the retry (state %d want %d calib_pending %d dma_busy %d domain %d armed %d at %lu now %lu ws %lu s %d)",
				      p.state, p.want_on, p.calib_pending, p.dma_busy, p.h.domain,
				      p.retry_armed, p.retry_at, p.now, p.ws_until, s);
				CHECK(p.now < p.ws_until, "aborted suspend without a wakeup source");
				break;
			}
			if (sysmmu_sys_suspend(&p)) {
				CHECK(0, "R3-S1: supplier refused after DECON accepted");
				break;
			}
			CHECK(p.state != ON, "system sleep with the screen lit");
			/* resume: the SysMMU first (no register access with mpd_off), then DECON */
			if (p.domain_level && p.h.domain && !p.h.mmu)
				p.h.mmu = 1;
			if (suspended_on)
				dp_on(&p);
			dp_schedule(&p);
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
		dp_on(&p);
	for (i = 0; i < 5 && p.state != ON; i++)
		dp_retry(&p);
	CHECK(p.state == ON, "no screen on after the failures stopped (state %d)", p.state);
	p.want_on = 0;
	dp_off(&p);
	CHECK(p.state == OFF && hw_safe(&p), "no clean screen off after the failures stopped");
	/* a failed off while the screen should stay off is retried to a clean off */
	p.inject = 1;
	for (i = 0; i < 200; i++) {
		p.want_on = 1;
		dp_on(&p);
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

/* the dp_unwind() filter: every undo it runs is allowed by what is ready */
static void s3_unwind_check(unsigned int done, unsigned int ready, int domain_level)
{
	unsigned int u = e9810_dp_unwind(done, domain_level, !!(ready & E9810_RDY_PD));

	if (!e9810_dp_step_ok(E9810_ST_OFF_DECON, ready))
		u &= ~(E9810_UNDO_TRIG | E9810_UNDO_DECON | E9810_UNDO_DSIM);
	if (!e9810_dp_step_ok(E9810_ST_OFF_PANEL, ready))
		u &= ~E9810_UNDO_PANEL;
	CHECK(!(u & (E9810_UNDO_DECON | E9810_UNDO_TRIG)) ||
	      e9810_dp_step_ok(E9810_ST_OFF_DECON, ready), "unwind DECON without its block");
	CHECK(!(u & E9810_UNDO_DSIM) || e9810_dp_step_ok(E9810_ST_OFF_DSIM, ready),
	      "unwind DSIM without its block");
	CHECK(!(u & E9810_UNDO_PANEL) || e9810_dp_step_ok(E9810_ST_OFF_PANEL, ready),
	      "unwind panel off without a link");
	if (u & E9810_UNDO_DOMAIN) {
		if (ready & E9810_RDY_MMU)	/* full off: DMA idle, SysMMU, clock, pd */
			CHECK(e9810_dp_step_ok(E9810_ST_OFF_DMA, ready) &&
			      e9810_dp_step_ok(E9810_ST_OFF_SYSMMU, ready) &&
			      e9810_dp_step_ok(E9810_ST_PD_OFF, ready), "full domain off not allowed");
		else				/* raw off: pd only */
			CHECK(e9810_dp_step_ok(E9810_ST_PD_OFF, ready), "raw domain off not allowed");
	}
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
			if (s3_on[i].st == E9810_ST_DPHY_RST)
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
	CHECK(e9810_dp_suspend_abort(1, 0) && e9810_dp_suspend_abort(0, 1) &&
	      !e9810_dp_suspend_abort(0, 0), "suspend abort");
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
	for (seed = 1; seed <= 40; seed++) {
		run_display(1, seed);
		run_display(0, seed);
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
