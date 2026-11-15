// SPDX-License-Identifier: GPL-2.0
/*
 * Host test of include/soc/samsung/exynos9810-touch-lp-model.h (crownlte
 * hw6, Documentation/crownlte/hardware-6.md section 1.6), the decisions of
 * sec_ts_y771.c for the touch low-power mode.
 *
 *  E  without a gesture (and no low-power state left) the plan is exactly
 *     sleep-2's e9810_ts_plan(), for every state;
 *  S  a simulation of the IC (sensing / sensing off / low power, resets
 *     with their BOOT_COMPLETE event pending until the IRQ is on) under
 *     random screen, suspend and gesture changes, with every IC step and
 *     the wake arming failing at random (also after the power-mode write
 *     landed). Checked after every apply:
 *       S1 SENSE_ON/OFF never sent to an IC in low power;
 *       S2 the low-power entry only from sensing, IRQ off;
 *       S3 the IRQ is on only with the screen on and the IC sensing, or
 *          in the low-power target with the entry verified;
 *       S4 wake armed only in the low-power target, entry verified, IRQ on;
 *       S5 unsettled only with a retry due;
 *     and liveness once the failures stop: settled within 2 applies in
 *     the wanted IC state (sleep-2's limit kept: a reset with sensing off
 *     and the IRQ off is not seen until the screen on);
 *  G  the 4.9 gesture decode for every type and power state;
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

	for (v = 0; v < 16; v++) {
		struct e9810_ts_state o = { v & 1, (v >> 1) & 1, (v >> 2) & 1, (v >> 3) & 1 };
		struct e9810_tlp_state n = { 0 };

		n.want_off = o.want_off;
		n.pm_suspended = o.pm_suspended;
		n.ic_off = o.ic_off;
		n.irq_off = o.irq_off;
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

struct sim {
	struct e9810_tlp_state s;
	int hw;			/* what the IC really does */
	int reset_pending;	/* BOOT_COMPLETE event waiting in the IC queue */
	int fail;		/* failures injected */
	int retry_due;
	unsigned int entries, exits, resets, seen;
};

static int failing(struct sim *m, unsigned int pct)
{
	return m->fail && rnd(100) < pct;
}

/*
 * The IRQ thread: a pending reset event is read once the IRQ is on; it
 * runs the screen work at once (mod_delayed_work(.., 0), also over a
 * pending retry) and drops coordinates until then. Returns 1 if seen.
 */
static int irq_thread(struct sim *m)
{
	if (!m->s.irq_off && m->reset_pending) {
		m->reset_pending = 0;
		m->seen++;
		e9810_tlp_ic_reset(&m->s);
		return 1;
	}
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
			m->exits++;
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
			CHECK(m->s.irq_off, "S2: LP entry with the IRQ on");
			CHECK(m->hw == HW_SENSING || m->hw == HW_LP,
			      "S2: LP entry from sensing off");
			m->s.ic_lp = 1;
			m->s.lp_ok = 0;
			if (failing(m, 25)) {
				if (rnd(2))
					m->hw = HW_LP;	/* landed, read back failed */
				m->retry_due = 1;
				return;
			}
			m->hw = HW_LP;
			m->s.lp_ok = 1;
			/* the entry ends with CLEAR_EVENT_STACK: older events are gone */
			m->reset_pending = 0;
			m->entries++;
			break;
		case E9810_TLP_IRQ_ON:
			m->s.irq_off = 0;
			/* screen on: the drain discards a pending reset (sleep-2) */
			if (!e9810_tlp_lp_target(&m->s))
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

static void check_state(struct sim *m)
{
	const struct e9810_tlp_state *s = &m->s;
	int lp_target = e9810_tlp_lp_target(s);
	int on_target = !s->want_off && !s->pm_suspended;

	CHECK(!s->ic_lp || !s->ic_off, "S: low power and sensing-off both set");
	CHECK(s->irq_off || (on_target && m->hw == HW_SENSING && !s->ic_lp) ||
	      (lp_target && s->lp_ok),
	      "S3: IRQ on (target on %d lp %d, hw %d, lp_ok %d)", on_target, lp_target,
	      m->hw, s->lp_ok);
	CHECK(!s->wake_on || (lp_target && s->lp_ok && !s->irq_off), "S4: wake armed outside LPM");
	CHECK(m->retry_due || e9810_tlp_settled(s), "S5: unsettled without a retry");
}

static void run_sim(unsigned int seed)
{
	struct sim m;
	int i, n;

	memset(&m, 0, sizeof(m));
	m.hw = HW_SENSING;
	m.fail = 1;
	rng = seed;
	for (i = 0; i < 8000; i++) {
		switch (rnd(8)) {
		case 0: m.s.want_off = 1; break;
		case 1: m.s.want_off = 0; break;
		case 2: m.s.pm_suspended = !m.s.pm_suspended; break;
		case 3: m.s.lp_want = !m.s.lp_want; break;
		case 4:
			if (rnd(4))
				continue;
			m.hw = HW_SENSING;	/* IC watchdog reset */
			m.reset_pending = 1;
			m.resets++;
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
		apply(&m);
		/* a reset seen by the IRQ thread runs the screen work at once */
		while (irq_thread(&m))
			apply(&m);
		check_state(&m);
	}
	/* liveness */
	for (n = 0; n < 3 && (!e9810_tlp_settled(&m.s) ||
			     (m.reset_pending && !m.s.irq_off)); n++) {
		irq_thread(&m);
		apply(&m);
		irq_thread(&m);
	}
	CHECK(n <= 2, "liveness: %d applies", n);
	CHECK(e9810_tlp_settled(&m.s), "liveness: not settled");
	if (e9810_tlp_lp_target(&m.s))
		CHECK(m.hw == HW_LP && !m.s.irq_off && m.s.wake_on && m.s.lp_ok,
		      "liveness: LPM not reached (hw %d)", m.hw);
	else if (m.s.want_off || m.s.pm_suspended)
		/*
		 * sleep-2's limit: an IC reset while sensing is off (IRQ off) is
		 * not seen; the IC senses until the screen on restores it.
		 */
		CHECK((m.hw == HW_SENSE_OFF || (m.hw == HW_SENSING && m.reset_pending)) &&
		      m.s.irq_off && !m.s.wake_on && !m.s.ic_lp,
		      "liveness: sensing not off (hw %d)", m.hw);
	else
		CHECK(m.hw == HW_SENSING && !m.s.irq_off && !m.s.wake_on && !m.s.ic_lp,
		      "liveness: not sensing (hw %d)", m.hw);
	if (seed == 1)
		printf("sim seed 1: %u LP entries, %u exits, %u IC resets (%u seen)\n",
		       m.entries, m.exits, m.resets, m.seen);
}

/* every state: the plan never asks for contradictory steps */
static void test_plans(void)
{
	unsigned int v;

	for (v = 0; v < 256; v++) {
		struct e9810_tlp_state s = {
			v & 1, (v >> 1) & 1, (v >> 2) & 1, (v >> 3) & 1,
			(v >> 4) & 1, (v >> 5) & 1, (v >> 6) & 1, (v >> 7) & 1 };
		unsigned int a = e9810_tlp_plan(&s);

		CHECK(!((a & E9810_TLP_SENSE_ON) && (a & E9810_TLP_SENSE_OFF)), "plan %#x: sense on+off", v);
		CHECK(!((a & E9810_TLP_LP_ENTER) && (a & E9810_TLP_LP_EXIT)), "plan %#x: lp enter+exit", v);
		CHECK(!((a & E9810_TLP_WAKE_ON) && (a & E9810_TLP_WAKE_OFF)) || !s.lp_ok ||
		      !e9810_tlp_lp_target(&s), "plan %#x: wake on+off", v);
		CHECK(!(a & E9810_TLP_LP_ENTER) || s.irq_off || (a & E9810_TLP_IRQ_OFF),
		      "plan %#x: entry without IRQ off", v);
		CHECK(!(a & E9810_TLP_LP_EXIT) || s.irq_off || (a & E9810_TLP_IRQ_OFF),
		      "plan %#x: exit without IRQ off", v);
		CHECK(!(a & E9810_TLP_WAKE_ON) || e9810_tlp_lp_target(&s), "plan %#x: wake outside LPM", v);
		/* screen on never keeps wake or low power */
		if (!s.want_off && !s.pm_suspended) {
			CHECK(!(a & (E9810_TLP_LP_ENTER | E9810_TLP_WAKE_ON | E9810_TLP_SENSE_OFF)),
			      "plan %#x: screen on enters LPM", v);
			CHECK(!s.wake_on || (a & E9810_TLP_WAKE_OFF), "plan %#x: screen on keeps wake", v);
			CHECK(!s.ic_lp || (a & E9810_TLP_LP_EXIT), "plan %#x: screen on keeps LPM", v);
		}
		/* no gesture: never the low-power entry */
		if (!s.lp_want)
			CHECK(!(a & (E9810_TLP_LP_ENTER | E9810_TLP_WAKE_ON)), "plan %#x: LPM without a gesture", v);
	}
	CHECK(e9810_lp_gesture_byte(E9810_LP_AOD) == 0x02 &&
	      e9810_lp_gesture_byte(E9810_LP_SPAY | E9810_LP_SINGLE_TAP) == 0x05 &&
	      e9810_lp_gesture_byte(E9810_LP_FORCE_KEY) == 0x20 && e9810_lp_gesture_byte(0x81) == 0,
	      "gesture byte (4.9 (mode & 0x4e) >> 1)");
	CHECK(e9810_lp_aod_entry(E9810_LP_AOD) == 2 && e9810_lp_aod_entry(E9810_LP_SPAY) == 0,
	      "0x9B at the entry");
	{
		int z[4] = { 0, 0, 0, 0 }, r[4] = { 1440, 600, 0, 2000 };

		CHECK(e9810_lp_aod_rect(z) == 1 && e9810_lp_aod_rect(r) == 2, "0x9B for set_aod_rect");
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
	      g.scrub_id == 0x0c, "G: force press in LPM -> HOME down");
	g.lp = 0;
	g.id = E9810_GST_PRESSURE_RELEASED;
	k = e9810_gesture_decode(&g);
	CHECK(k == (E9810_GK_SCRUB | E9810_GK_XY | E9810_GK_HOME_UP | E9810_GK_BLACK_UI) &&
	      g.scrub_id == 0x0d, "G: release after an LPM press, awake -> HOME up");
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
	for (seed = 1; seed <= 200; seed++)
		run_sim(seed);
	printf("touch-lp-model-test: %d checks, %d failures\n", checks, fails);
	return fails != 0;
}
