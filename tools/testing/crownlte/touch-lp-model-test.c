// SPDX-License-Identifier: GPL-2.0
/*
 * Host test of include/soc/samsung/exynos9810-touch-lp-model.h (crownlte
 * hw6, Documentation/crownlte/hardware-6.md section 1.6), the decisions of
 * sec_ts_y771.c for the touch low-power mode.
 *
 *  E  without a gesture (and no low-power state left) the plan is exactly
 *     sleep-2's e9810_ts_plan(), for every state;
 *  S  a simulation of the IC (sensing / sensing off / low power with the
 *     gesture byte, 0x9B and AOD rect it really holds; resets whose
 *     BOOT_COMPLETE stays queued until the IRQ is on; the storm guard's own
 *     IRQ mask) under random screen, suspend, gesture-command (flags, rect,
 *     with their immediate 4.9 writes), wake-policy, storm and recovery
 *     events, with every IC step and the wake arming failing at random
 *     (also after the power-mode write landed). Checked after every apply:
 *       S1 SENSE_ON/OFF never sent to an IC in low power; the entry only
 *          from verified sensing with the IRQ off;
 *       S2 the IRQ (both masks off) only screen-on-and-sensing or in
 *          verified low power;
 *       S3 settled in low power: the IC holds the wanted sponge flags,
 *          gesture byte, 0x9B and (with AOD) rect (r1 S1, S4; r2: also after
 *          several commands with immediate, failing sponge flag writes);
 *       S4 the wake armed exactly as its policy says (r1 S3), never while
 *          the storm guard masks the IRQ (r1 S6);
 *       S5 unsettled only with a retry due;
 *     a suspend sleeps with low power wanted only when it is established
 *     (wake as its policy), refuses at most E9810_TLP_SUSPEND_TRIES - 1
 *     times per screen-off interval (int14 r1: an accepted attempt does not
 *     refill it), then falls back (r1 S2); liveness once the failures
 *     stop: settled within 3 applies in the wanted IC state (sleep-2's
 *     limit kept: a reset with sensing off and the IRQ off is not seen
 *     until the screen on);
 *  G  the 4.9 gesture decode for every type and power state, and the
 *     held home key released by a reset or a low-power exit (r1 S5);
 *  D  the 4.9 LPM single-tap pairing (40-450 ms, 250 in x and y).
 */
#include <stdio.h>
#include <string.h>
#include "exynos9810-display-model.h"
#include "exynos9810-touch-lp-model.h"

static int checks, fails;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; if (fails < 30) { \
	printf("FAIL: " __VA_ARGS__); printf("\n"); } } } while (0)

static unsigned int rng = 1;
static unsigned int rnd(unsigned int n)
{
	rng = rng * 1103515245u + 12345u;
	return (rng >> 16) % n;
}

/* ---- E: equivalence with sleep-2 ---------------------------------------- */

static void test_equiv(void)
{
	unsigned int v;

	for (v = 0; v < 64; v++) {
		struct e9810_ts_state o = { v & 1, (v >> 1) & 1, (v >> 2) & 1, (v >> 3) & 1 };
		struct e9810_tlp_state n;

		memset(&n, 0, sizeof(n));
		n.want_off = o.want_off;
		n.pm_suspended = o.pm_suspended;
		n.ic_off = o.ic_off;
		n.irq_off = o.irq_off;
		n.may_wake = (v >> 4) & 1;	/* policy inputs: no effect without a gesture */
		n.fallback = (v >> 5) & 1;
		n.aod_ic = -1;
		CHECK(e9810_tlp_plan(&n) == e9810_ts_plan(&o),
		      "E: state %#x plan %#x != sleep-2 %#x", v, e9810_tlp_plan(&n), e9810_ts_plan(&o));
	}
	CHECK((unsigned int)E9810_TLP_IRQ_OFF == (unsigned int)E9810_TS_IRQ_OFF &&
	      (unsigned int)E9810_TLP_SENSE_OFF == (unsigned int)E9810_TS_SENSE_OFF &&
	      (unsigned int)E9810_TLP_SENSE_ON == (unsigned int)E9810_TS_SENSE_ON &&
	      (unsigned int)E9810_TLP_IRQ_ON == (unsigned int)E9810_TS_IRQ_ON,
	      "E: action bits differ from sleep-2");
}

/* ---- S: simulation --------------------------------------------------- */

enum { HW_SENSING, HW_SENSE_OFF, HW_LP };

static const unsigned int flag_sets[] = {
	0, E9810_LP_AOD, E9810_LP_SINGLE_TAP, E9810_LP_SPAY,
	E9810_LP_AOD | E9810_LP_SINGLE_TAP, E9810_LP_SPAY | E9810_LP_SINGLE_TAP,
};

struct sim {
	struct e9810_tlp_state s;
	int rect[4];
	/* the IC */
	int hw, hw_gesture, hw_aod, hw_rect_ok;
	unsigned int hw_sponge;		/* r2: the sponge flags the IC holds */
	int reset_pending;
	int fail;
	int retry_due;
	unsigned int susp_fails, aborts_in_row, max_aborts, fallbacks, sleeps, entries, syncs;
	unsigned int aborts_off;	/* int14 r1: refused suspends this screen off */
};

static int failing(struct sim *m, unsigned int pct)
{
	return m->fail && rnd(100) < pct;
}

static void derive(struct sim *m)
{
	m->s.aod_want = (int)e9810_lp_aod_want(m->s.want_flags, m->rect);
}

static int irq_live(const struct sim *m)
{
	return !m->s.irq_off && !m->s.storm;
}

/* the IRQ thread: a pending reset event is read once the IRQ is live */
static int irq_thread(struct sim *m)
{
	if (irq_live(m) && m->reset_pending) {
		m->reset_pending = 0;
		e9810_tlp_ic_reset(&m->s);
		return 1;
	}
	return 0;
}

/* hw_rect_ok: the IC holds the wanted rect (a failed write of a new one leaves the old) */
static int write_rect(struct sim *m)
{
	if (failing(m, 20)) {
		m->hw_rect_ok = 0;
		return -1;
	}
	m->hw_rect_ok = 1;
	m->s.rect_dirty = 0;
	return 0;
}

/* sec_ts_screen_apply(): one plan, steps in e9810_tlp_order */
static void apply(struct sim *m)
{
	unsigned int a = e9810_tlp_plan(&m->s), i;

	m->retry_due = 0;
	for (i = 0; i < E9810_TLP_NSTEPS; i++) {
		unsigned int b = e9810_tlp_order[i];

		if (!(a & b))
			continue;
		switch (b) {
		case E9810_TLP_WAKE_OFF:
			m->s.wake_on = 0;
			break;
		case E9810_TLP_IRQ_OFF:
			m->s.irq_off = 1;
			break;
		case E9810_TLP_LP_EXIT:
			CHECK(m->s.irq_off, "S: LP exit with the IRQ on");
			m->s.lp_ok = 0;	/* from here the IC may have left the entry's settings */
			if (failing(m, 25)) {
				if (rnd(2))
					m->hw = HW_SENSING;	/* landed, read back failed */
				m->retry_due = 1;
				return;
			}
			if (m->hw == HW_LP)
				m->hw = HW_SENSING;
			m->s.ic_lp = 0;
			m->s.lp_ok = 0;
			break;
		case E9810_TLP_SENSE_OFF:
			CHECK(m->hw != HW_LP, "S1: SENSE_OFF to an IC in low power");
			if (failing(m, 25)) {
				m->retry_due = 1;
				return;
			}
			m->hw = HW_SENSE_OFF;
			m->s.ic_off = 1;
			break;
		case E9810_TLP_SENSE_ON:
			CHECK(m->hw != HW_LP, "S1: SENSE_ON to an IC in low power");
			if (failing(m, 25)) {
				m->retry_due = 1;
				return;
			}
			m->hw = HW_SENSING;
			m->s.ic_off = 0;
			break;
		case E9810_TLP_LP_ENTER:
			CHECK(m->s.irq_off, "S1: LP entry with the IRQ on");
			CHECK(m->hw == HW_SENSING, "S1: LP entry not from sensing (hw %d)", m->hw);
			m->s.ic_lp = 1;
			m->s.lp_ok = 0;
			if (failing(m, 25)) {
				if (rnd(2))
					m->hw = HW_LP;	/* landed, read back failed */
				m->retry_due = 1;
				return;
			}
			m->hw_sponge = m->s.want_flags;	/* the entry writes the flags first */
			m->hw_gesture = (int)e9810_lp_gesture_byte(m->s.want_flags);
			m->hw_aod = m->s.aod_want;
			m->hw = HW_LP;
			/*
			 * r1 S4: with AOD the rect is part of every entry (also after a
			 * reset nobody saw); its failure fails the entry
			 */
			if ((m->s.want_flags & E9810_LP_AOD) && write_rect(m)) {
				m->retry_due = 1;
				return;
			}
			m->s.lp_ok = 1;
			m->s.ic_flags = m->s.want_flags;
			m->s.aod_ic = m->s.aod_want;
			m->reset_pending = 0;	/* CLEAR_EVENT_STACK */
			m->entries++;
			break;
		case E9810_TLP_LP_SYNC:
			CHECK(m->hw == HW_LP || m->reset_pending || m->s.storm,
			      "S: sync outside low power");
			if (m->s.rect_dirty && (m->s.want_flags & E9810_LP_AOD) && write_rect(m)) {
				m->retry_due = 1;
				return;
			}
			if (m->s.aod_ic != m->s.aod_want) {
				if (failing(m, 20)) {
					m->s.aod_ic = -1;
					m->retry_due = 1;
					return;
				}
				m->hw_aod = m->s.aod_want;
				m->s.aod_ic = m->s.aod_want;
			}
			m->syncs++;
			break;
		case E9810_TLP_IRQ_ON:
			m->s.irq_off = 0;
			/* screen on: the drain discards a pending reset (sleep-2) */
			if (!e9810_tlp_lp_target(&m->s) && !m->s.storm)
				m->reset_pending = 0;
			break;
		case E9810_TLP_WAKE_ON:
			if (failing(m, 15)) {
				m->retry_due = 1;
				return;
			}
			m->s.wake_on = 1;
			break;
		}
	}
}

static void run_work(struct sim *m)
{
	apply(m);
	while (irq_thread(m))	/* a seen reset runs the screen work at once */
		apply(m);
}

/* the gesture commands (4.9: the writes happen at once, under screen_lock) */
static void command(struct sim *m)
{
	switch (rnd(3)) {
	case 0:	/* spay/aod/singletap_enable: the flags, written at once (r2) */
		m->s.want_flags = flag_sets[rnd(sizeof(flag_sets) / sizeof(flag_sets[0]))];
		e9810_tlp_flags_written(&m->s.ic_flags);
		if (!failing(m, 30))
			m->hw_sponge = m->s.want_flags;
		if ((m->s.want_flags & E9810_LP_AOD) && rnd(2)) {
			/* aod_enable,1: the default rect, written at once */
			m->rect[0] = 4095;
			m->rect[1] = 4095;
			m->rect[2] = m->rect[3] = 0;
			if (write_rect(m))
				m->s.rect_dirty = 1;
		}
		break;
	case 1:	/* set_aod_rect */
		if (rnd(3)) {
			m->rect[0] = 1440;
			m->rect[1] = 600;
			m->rect[2] = 0;
			m->rect[3] = (int)rnd(2000);
		} else {
			memset(m->rect, 0, sizeof(m->rect));
		}
		if (write_rect(m))
			m->s.rect_dirty = 1;
		derive(m);
		if (m->s.lp_ok && m->hw == HW_LP) {
			if (failing(m, 20)) {
				m->s.aod_ic = -1;
			} else {
				m->hw_aod = m->s.aod_want;
				m->s.aod_ic = m->s.aod_want;
			}
		}
		break;
	default:	/* power/wakeup */
		m->s.may_wake = !m->s.may_wake;
		break;
	}
	derive(m);
}

static void check_state(struct sim *m)
{
	const struct e9810_tlp_state *s = &m->s;
	int lp_target = e9810_tlp_lp_target(s);
	int on_target = !s->want_off && !s->pm_suspended;

	CHECK(!s->ic_lp || !s->ic_off, "S: low power and sensing-off both set");
	CHECK(!irq_live(m) || (on_target && m->hw == HW_SENSING && !s->ic_lp) ||
	      (lp_target && s->lp_ok),
	      "S2: IRQ live (target on %d lp %d, hw %d, lp_ok %d)", on_target, lp_target,
	      m->hw, s->lp_ok);
	CHECK(!s->wake_on || (lp_target && s->lp_ok && !s->storm && s->may_wake),
	      "S4: wake armed outside its policy (lp %d ok %d storm %d may %d)",
	      lp_target, s->lp_ok, s->storm, s->may_wake);
	CHECK(m->retry_due || e9810_tlp_settled(s), "S5: unsettled without a retry");
	if (e9810_tlp_settled(s) && lp_target && !m->reset_pending && !s->storm) {
		CHECK(m->hw == HW_LP && m->hw_gesture == (int)e9810_lp_gesture_byte(s->want_flags),
		      "S3: settled with the IC gesture byte %#x, wanted flags %#x (hw %d)",
		      m->hw_gesture, s->want_flags, m->hw);
		CHECK(m->hw_sponge == s->want_flags, "S3: settled with sponge flags %#x, wanted %#x",
		      m->hw_sponge, s->want_flags);
		CHECK(m->hw_aod == s->aod_want, "S3: settled with 0x9B %d, wanted %d",
		      m->hw_aod, s->aod_want);
		CHECK(!(s->want_flags & E9810_LP_AOD) || m->hw_rect_ok, "S3: settled with AOD and no rect");
		CHECK(s->wake_on == s->may_wake, "S4: settled with wake %d, policy %d",
		      s->wake_on, s->may_wake);
	}
}

/* sec_ts_pm_suspend(); returns 1 if the system sleeps */
static int suspend(struct sim *m)
{
	int d;

	m->s.pm_suspended = 1;
	apply(m);
	while (irq_thread(m))
		apply(m);
	d = e9810_tlp_suspend_decide(&m->s, &m->susp_fails);
	if (d == E9810_TLP_SUSP_ABORT) {
		m->s.pm_suspended = 0;	/* no .resume after a failed .suspend */
		m->aborts_in_row++;
		m->aborts_off++;
		CHECK(m->aborts_off < E9810_TLP_SUSPEND_TRIES,
		      "int14 r1: %u refused suspends in one screen-off interval", m->aborts_off);
		if (m->aborts_in_row > m->max_aborts)
			m->max_aborts = m->aborts_in_row;
		return 0;
	}
	if (d == E9810_TLP_SUSP_FALLBACK) {
		m->s.fallback = 1;
		m->fallbacks++;
		apply(m);	/* SENSE_OFF, wake off; its failure does not block (int13) */
	}
	m->aborts_in_row = 0;
	CHECK(d == E9810_TLP_SUSP_FALLBACK || !e9810_tlp_lp_target(&m->s) ||
	      e9810_tlp_lp_established(&m->s), "S2: slept without the wanted low power");
	CHECK(!m->s.wake_on || !m->s.storm, "S2: slept with the wake armed on a masked IRQ");
	m->sleeps++;
	/* resume */
	m->s.pm_suspended = 0;
	run_work(m);
	return 1;
}

static void run_sim(unsigned int seed)
{
	struct sim m;
	int i, n;

	memset(&m, 0, sizeof(m));
	m.hw = HW_SENSING;
	m.fail = 1;
	m.s.aod_ic = -1;
	m.s.may_wake = 1;
	m.s.rect_dirty = 1;
	derive(&m);
	rng = seed;
	for (i = 0; i < 8000; i++) {
		switch (rnd(11)) {
		case 0:
			m.s.want_off = 1;
			break;
		case 1:
			m.s.want_off = 0;
			m.s.fallback = 0;	/* the screen on clears the fallback */
			m.susp_fails = 0;
			m.aborts_in_row = 0;
			m.aborts_off = 0;
			break;
		case 2:
			suspend(&m);
			check_state(&m);
			continue;
		case 3:
		case 4:
			/* r2: up to three commands before the screen work runs */
			for (n = (int)rnd(3); n >= 0; n--)
				command(&m);
			break;
		case 5:
			if (rnd(4))
				continue;
			m.hw = HW_SENSING;	/* IC watchdog reset: every sponge parameter lost */
			m.hw_rect_ok = 0;
			m.reset_pending = 1;
			break;
		case 6:
			if (rnd(3))
				continue;
			m.s.storm = 1;		/* the storm guard masks the IRQ */
			break;
		case 7:
			m.s.storm = 0;		/* its bounded recovery */
			break;
		default:
			if (!m.retry_due)
				continue;
			break;
		}
		if (i > 7000)
			m.fail = 0;
		if (irq_thread(&m))
			apply(&m);
		run_work(&m);
		check_state(&m);
	}
	m.s.storm = 0;
	for (n = 0; n < 4 && (!e9810_tlp_settled(&m.s) ||
			     (m.reset_pending && irq_live(&m))); n++)
		run_work(&m);
	CHECK(n <= 3, "liveness: %d applies", n);
	CHECK(e9810_tlp_settled(&m.s), "liveness: not settled");
	if (e9810_tlp_lp_target(&m.s))
		CHECK(m.hw == HW_LP && irq_live(&m) && m.s.wake_on == m.s.may_wake && m.s.lp_ok &&
		      m.hw_gesture == (int)e9810_lp_gesture_byte(m.s.want_flags) &&
		      m.hw_aod == m.s.aod_want, "liveness: LPM not reached (hw %d)", m.hw);
	else if (m.s.want_off || m.s.pm_suspended)
		CHECK((m.hw == HW_SENSE_OFF || (m.hw == HW_SENSING && m.reset_pending)) &&
		      m.s.irq_off && !m.s.wake_on && !m.s.ic_lp,
		      "liveness: sensing not off (hw %d)", m.hw);
	else
		CHECK(m.hw == HW_SENSING && !m.s.irq_off && !m.s.wake_on && !m.s.ic_lp,
		      "liveness: not sensing (hw %d)", m.hw);
	CHECK(m.max_aborts < E9810_TLP_SUSPEND_TRIES, "S2: %u refused suspends in a row",
	      m.max_aborts);
	if (seed == 1)
		printf("sim seed 1: %u LP entries, %u syncs, %u sleeps, %u fallbacks, max %u refused in a row\n",
		       m.entries, m.syncs, m.sleeps, m.fallbacks, m.max_aborts);
}

/* a broken IC (every write fails): sleep happens within the bounded tries */
static void test_broken_ic(void)
{
	struct sim m;
	int i, slept = 0;

	memset(&m, 0, sizeof(m));
	m.hw = HW_SENSING;
	m.s.aod_ic = -1;
	m.s.may_wake = 1;
	m.s.want_flags = E9810_LP_AOD;
	m.s.want_off = 1;
	derive(&m);
	for (i = 0; i < 10 && !slept; i++) {
		/* the suspend's apply: every IC step fails, only the IRQ/wake steps run */
		unsigned int a;

		m.s.pm_suspended = 1;
		a = e9810_tlp_plan(&m.s);
		if (a & E9810_TLP_WAKE_OFF)
			m.s.wake_on = 0;
		if (a & E9810_TLP_IRQ_OFF)
			m.s.irq_off = 1;
		switch (e9810_tlp_suspend_decide(&m.s, &m.susp_fails)) {
		case E9810_TLP_SUSP_ABORT:
			m.s.pm_suspended = 0;
			break;
		case E9810_TLP_SUSP_FALLBACK:
			m.s.fallback = 1;
			slept = i + 1;
			break;
		default:
			slept = i + 1;
			break;
		}
	}
	CHECK(slept == E9810_TLP_SUSPEND_TRIES, "S2: broken IC slept at attempt %d", slept);
	CHECK(!e9810_tlp_lp_target(&m.s) && !(e9810_tlp_plan(&m.s) & E9810_TLP_WAKE_ON),
	      "S2: the fallback still wants low power or the wake");
}

/* every state: the plan never asks for contradictory steps */
static void test_plans(void)
{
	unsigned int v;

	for (v = 0; v < 4096; v++) {
		struct e9810_tlp_state s;
		unsigned int a;

		memset(&s, 0, sizeof(s));
		s.want_off = v & 1;
		s.pm_suspended = (v >> 1) & 1;
		s.want_flags = (v >> 2) & 1 ? E9810_LP_AOD : 0;
		s.ic_off = (v >> 3) & 1;
		s.irq_off = (v >> 4) & 1;
		s.ic_lp = (v >> 5) & 1;
		s.lp_ok = (v >> 6) & 1;
		s.wake_on = (v >> 7) & 1;
		s.storm = (v >> 8) & 1;
		s.may_wake = (v >> 9) & 1;
		s.fallback = (v >> 10) & 1;
		s.ic_flags = (v >> 11) & 1 ? E9810_LP_AOD : E9810_LP_SINGLE_TAP;
		s.aod_want = 2;
		s.aod_ic = 2;
		a = e9810_tlp_plan(&s);
		CHECK(!((a & E9810_TLP_SENSE_ON) && (a & E9810_TLP_SENSE_OFF)), "plan %#x: sense on+off", v);
		CHECK(!((a & E9810_TLP_WAKE_ON) && (a & E9810_TLP_WAKE_OFF)) ||
		      !e9810_tlp_lp_current(&s), "plan %#x: wake on+off", v);
		CHECK(!(a & E9810_TLP_LP_ENTER) || s.irq_off || (a & E9810_TLP_IRQ_OFF),
		      "plan %#x: entry without IRQ off", v);
		CHECK(!(a & E9810_TLP_LP_ENTER) || !s.ic_lp || (a & E9810_TLP_LP_EXIT),
		      "plan %#x: entry without leaving a low power first", v);
		CHECK(!(a & E9810_TLP_LP_EXIT) || s.irq_off || (a & E9810_TLP_IRQ_OFF),
		      "plan %#x: exit without IRQ off", v);
		CHECK(!(a & E9810_TLP_WAKE_ON) || (e9810_tlp_lp_target(&s) && s.may_wake && !s.storm),
		      "plan %#x: wake outside its policy", v);
		if (!s.want_off && !s.pm_suspended) {
			CHECK(!(a & (E9810_TLP_LP_ENTER | E9810_TLP_WAKE_ON | E9810_TLP_SENSE_OFF)),
			      "plan %#x: screen on enters LPM", v);
			CHECK(!s.wake_on || (a & E9810_TLP_WAKE_OFF), "plan %#x: screen on keeps wake", v);
			CHECK(!s.ic_lp || (a & E9810_TLP_LP_EXIT), "plan %#x: screen on keeps LPM", v);
		}
		if (!s.want_flags || s.fallback)
			CHECK(!(a & (E9810_TLP_LP_ENTER | E9810_TLP_WAKE_ON | E9810_TLP_LP_SYNC)),
			      "plan %#x: LPM without a gesture / after the fallback", v);
		if (s.storm && s.wake_on && e9810_tlp_lp_target(&s))
			CHECK(a & E9810_TLP_WAKE_OFF, "plan %#x: storm keeps the wake", v);
	}
	CHECK(e9810_lp_gesture_byte(E9810_LP_AOD) == 0x02 &&
	      e9810_lp_gesture_byte(E9810_LP_SPAY | E9810_LP_SINGLE_TAP) == 0x05 &&
	      e9810_lp_gesture_byte(E9810_LP_FORCE_KEY) == 0x20 && e9810_lp_gesture_byte(0x81) == 0,
	      "gesture byte (4.9 (mode & 0x4e) >> 1)");
	{
		int z[4] = { 0, 0, 0, 0 }, r[4] = { 1440, 600, 0, 2000 };

		CHECK(e9810_lp_aod_want(E9810_LP_AOD, r) == 2 && e9810_lp_aod_want(E9810_LP_AOD, z) == 1 &&
		      e9810_lp_aod_want(E9810_LP_SPAY, r) == 0, "0x9B wanted");
	}
}

/* ---- G: gesture decode --------------------------------------------------- */

static void test_gestures(void)
{
	struct e9810_gesture g;
	unsigned int k;

	memset(&g, 0, sizeof(g));
	g.stype = E9810_GST_SPAY;
	k = e9810_gesture_decode(&g);
	CHECK(k == (E9810_GK_SCRUB | E9810_GK_BLACK_UI) && g.scrub_id == 0x04, "G: spay");

	memset(&g, 0, sizeof(g));
	g.stype = E9810_GST_DOUBLE_TAP;
	g.lp = 1;
	g.d1 = 0x5a; g.d2 = 0xa5; g.d3 = 0x3c;
	k = e9810_gesture_decode(&g);
	CHECK(k == (E9810_GK_SCRUB | E9810_GK_XY | E9810_GK_POWER) && g.scrub_id == 0x0b &&
	      g.x == 0x5a3 && g.y == 0xa5c, "G: double tap in LPM -> KEY_POWER, x %#x y %#x", g.x, g.y);
	g.lp = 0;
	k = e9810_gesture_decode(&g);
	CHECK(k == (E9810_GK_SCRUB | E9810_GK_XY | E9810_GK_BLACK_UI), "G: double tap awake -> BLACK_UI");

	memset(&g, 0, sizeof(g));
	g.stype = E9810_GST_SINGLE_TAP;
	g.lp = 1;
	k = e9810_gesture_decode(&g);
	CHECK(k == (E9810_GK_SCRUB | E9810_GK_XY) && g.scrub_id == 0x08, "G: first single tap in LPM: no key");
	g.dt2w = 1;
	k = e9810_gesture_decode(&g);
	CHECK(k == (E9810_GK_SCRUB | E9810_GK_XY | E9810_GK_POWER), "G: paired single tap in LPM -> KEY_POWER");
	g.lp = 0;
	k = e9810_gesture_decode(&g);
	CHECK(k == (E9810_GK_SCRUB | E9810_GK_XY | E9810_GK_BLACK_UI), "G: single tap awake -> BLACK_UI");

	/* force (pressure home key) */
	memset(&g, 0, sizeof(g));
	g.stype = E9810_GST_FORCE;
	g.lp = 1;
	g.id = E9810_GST_PRESSURE_TOUCHED;
	k = e9810_gesture_decode(&g);
	CHECK(k == (E9810_GK_SCRUB | E9810_GK_XY | E9810_GK_HOME_DOWN | E9810_GK_SYNC_MID) &&
	      g.scrub_id == 0x0c && g.home_down, "G: force press in LPM -> HOME down");
	g.lp = 0;
	g.id = E9810_GST_PRESSURE_RELEASED;
	k = e9810_gesture_decode(&g);
	CHECK(k == (E9810_GK_SCRUB | E9810_GK_XY | E9810_GK_HOME_UP | E9810_GK_BLACK_UI) &&
	      g.scrub_id == 0x0d && !g.home_down, "G: release after an LPM press, awake -> HOME up");
	k = e9810_gesture_decode(&g);
	CHECK(k == (E9810_GK_SCRUB | E9810_GK_XY | E9810_GK_BLACK_UI) && g.scrub_id == 0x06,
	      "G: plain pressure release awake");
	g.id = E9810_GST_PRESSURE_TOUCHED;
	k = e9810_gesture_decode(&g);
	CHECK(k == (E9810_GK_SCRUB | E9810_GK_XY | E9810_GK_BLACK_UI) && g.scrub_id == 0x05,
	      "G: pressure touched awake");
	g.lp = 1;
	g.id = E9810_GST_PRESSURE_RELEASED;
	k = e9810_gesture_decode(&g);
	CHECK(k == (E9810_GK_SCRUB | E9810_GK_XY | E9810_GK_HOME_UP | E9810_GK_BLACK_UI |
		    E9810_GK_SYNC_MID) && g.scrub_id == 0x0e, "G: force release in LPM");

	/* r1 S5: a held home key is released by a reset / overflow / LP exit */
	memset(&g, 0, sizeof(g));
	g.stype = E9810_GST_FORCE;
	g.lp = 1;
	g.id = E9810_GST_PRESSURE_TOUCHED;
	e9810_gesture_decode(&g);
	CHECK(g.home_down, "G: press held");
	CHECK(e9810_gesture_release(&g.home_down) == E9810_GK_HOME_UP && !g.home_down,
	      "G: the release-all releases the held home key");
	CHECK(e9810_gesture_release(&g.home_down) == 0, "G: nothing held, nothing released");
	e9810_gesture_decode(&g);	/* pressed again in LPM, then the LP exit */
	CHECK(e9810_gesture_release(&g.home_down) == E9810_GK_HOME_UP, "G: LP exit releases it");

	for (k = 0; k < 16; k++) {
		if (k == 0 || k == 1 || k == 2 || k == 4)
			continue;
		memset(&g, 0, sizeof(g));
		g.stype = k;
		g.scrub_id = 0x77;
		CHECK(!e9810_gesture_decode(&g) && g.scrub_id == 0x77, "G: unknown type %u", k);
	}
}

/* ---- D: single-tap pairing ----------------------------------------------- */

static void test_dt2w(void)
{
	struct e9810_dt2w d = { 0 };

	CHECK(!e9810_dt2w_tap(&d, 1000, 100, 100), "D: first tap");
	CHECK(e9810_dt2w_tap(&d, 1200, 300, 340), "D: second tap 200 ms, dx 200 dy 240");
	CHECK(!e9810_dt2w_tap(&d, 1300, 300, 340), "D: after a match the pair restarts");
	CHECK(!e9810_dt2w_tap(&d, 1330, 300, 340), "D: 30 ms is too fast (restarts)");
	CHECK(!e9810_dt2w_tap(&d, 1800, 300, 340), "D: 470 ms is too slow");
	CHECK(!e9810_dt2w_tap(&d, 1900, 600, 340), "D: dx 300 too far");
	CHECK(e9810_dt2w_tap(&d, 2000, 650, 300), "D: dx 50 dy 40, 100 ms");
	CHECK(!e9810_dt2w_tap(&d, 2100, 650, 300), "D: restart");
	CHECK(!e9810_dt2w_tap(&d, 2140, 650, 300), "D: exactly 40 ms is not after 40");
	CHECK(!e9810_dt2w_tap(&d, 2590, 650, 300), "D: exactly 450 ms is not before 450");
	CHECK(e9810_dt2w_tap(&d, 2839, 650, 549), "D: 249 ms, dy 249");
	d.last_ms = (unsigned long)-100;
	d.last_x = 10;
	d.last_y = 10;
	CHECK(e9810_dt2w_tap(&d, 100, 10, 10), "D: wrap of the ms clock");
	CHECK(!e9810_dt2w_tap(&d, 0, 10, 10) && d.last_ms == 1, "D: time 0 stored as pending");
}

int main(void)
{
	unsigned int seed;

	test_equiv();
	test_plans();
	test_gestures();
	test_dt2w();
	test_broken_ic();
	for (seed = 1; seed <= 200; seed++)
		run_sim(seed);
	printf("touch-lp-model-test: %d checks, %d failures\n", checks, fails);
	return fails != 0;
}
