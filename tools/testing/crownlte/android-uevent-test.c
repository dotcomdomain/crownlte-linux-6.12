// SPDX-License-Identifier: GPL-2.0
/*
 * Host test of android_uevent_plan() and android_work()'s commit rule
 * (drivers/usb/gadget/android_configfs_uevent_state.h; r9 Sol R1-S1, r10 Sol
 * R2-S10). A model of the setters (queue the work only on a change), the
 * work in two phases (plan + send; then the reported state follows the last
 * successful send, android_uevent_reported(), and a failed send re-runs the
 * work up to ANDROID_UEV_RETRIES times, then gives up until the next change), setters racing between the phases, a
 * freeze holding the queued work until the thaw (system_freezable_wq), send
 * failures, and user space's view (the last USB_STATE it got).
 * Invariant: when no work is pending or in flight and the retries were not
 * exhausted since the last state change, the view equals the state. Checked
 * on every sequence of up to 7 of the 9 operations (exhaustive), 2,000,000
 * random ones, the Sol R1-S1 interleaving, a give-up followed by a change,
 * and the pre-r9 logic must fail the S1 interleaving.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "android_configfs_uevent_state.h"

static int checks, fails;
#define T(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

enum { V_DISC, V_CONN, V_CFG };
struct m {
	bool connected, configured, sw_connected, sw_configured;
	bool pending, frozen, mid, failed, fail_next, gaveup;
	bool new_c, new_f;
	unsigned int retries, last;
	int view;
	int old;	/* 1: the pre-r9 work (atomic, no failures) */
};

static int eff(const struct m *s)
{
	return !s->connected ? V_DISC : s->configured ? V_CFG : V_CONN;
}

static unsigned int old_plan(bool connected, bool configured, bool *sw_c)
{
	unsigned int ev = 0;

	if (connected != *sw_c) {
		ev |= connected ? ANDROID_UEV_CONNECTED : ANDROID_UEV_DISCONNECTED;
		*sw_c = connected;
	}
	if (configured)
		ev |= ANDROID_UEV_CONFIGURED;
	return ev;
}

static void send(struct m *s, int v, unsigned int bit)
{
	if (s->fail_next) {
		s->fail_next = false;
		s->failed = true;
		return;
	}
	s->view = v;
	s->last = bit;
}

static void work_begin(struct m *s)
{
	unsigned int ev;

	if (!s->pending || s->frozen || s->mid)
		return;
	s->pending = false;
	if (s->old) {
		ev = old_plan(s->connected, s->configured, &s->sw_connected);
	} else {
		s->new_c = s->sw_connected;
		s->new_f = s->sw_configured;
		ev = android_uevent_plan(s->connected, s->configured, &s->new_c, &s->new_f);
		s->mid = true;
		s->failed = false;
		s->last = 0;
	}
	if (ev & ANDROID_UEV_CONNECTED)
		send(s, V_CONN, ANDROID_UEV_CONNECTED);
	if (ev & ANDROID_UEV_CONFIGURED)
		send(s, V_CFG, ANDROID_UEV_CONFIGURED);
	if (ev & ANDROID_UEV_DISCONNECTED)
		send(s, V_DISC, ANDROID_UEV_DISCONNECTED);
}

static void work_commit(struct m *s)
{
	if (!s->mid)
		return;
	s->mid = false;
	android_uevent_reported(s->last, &s->sw_connected, &s->sw_configured);
	if (!s->failed) {
		s->retries = 0;
	} else if (s->retries < ANDROID_UEV_RETRIES) {
		s->retries++;
		s->pending = true;
	} else {
		s->retries = 0;
		s->gaveup = true;
	}
}

/* op: 0/1 set_connected f/t, 2/3 set_configured f/t, 4 work plan+send, 5 work commit,
 * 6 freeze, 7 thaw, 8 the next send fails */
static void op(struct m *s, int o)
{
	switch (o) {
	case 0: case 1:
		if (s->connected != (o == 1)) { s->connected = o == 1; s->pending = true; s->gaveup = false; }
		break;
	case 2: case 3:
		if (s->configured != (o == 3)) { s->configured = o == 3; s->pending = true; s->gaveup = false; }
		break;
	case 4: work_begin(s); if (s->old) s->mid = false; break;
	case 5: work_commit(s); break;
	case 6: s->frozen = true; break;
	case 7: s->frozen = false; break;
	case 8: s->fail_next = true; break;
	}
}

static int quiet_ok(const struct m *s)
{
	return s->pending || s->mid || s->gaveup || s->view == eff(s);
}

static int settle_ok(struct m *s)
{
	s->frozen = false;
	s->fail_next = false;
	for (int i = 0; i < 20 && (s->pending || s->mid); i++) {
		work_begin(s);
		work_commit(s);
	}
	return !s->pending && !s->mid && (s->gaveup || s->view == eff(s));
}

static int seq_ok(const int *ops, int n, int old)
{
	struct m s;

	memset(&s, 0, sizeof(s));
	s.old = old;
	for (int i = 0; i < n; i++) {
		op(&s, ops[i]);
		if (!old && !quiet_ok(&s))
			return 0;
		if (old && !s.pending && s.view != eff(&s))
			return 0;
	}
	return settle_ok(&s);
}

int main(void)
{
	/* Sol R1-S1: configured; suspend: disconnect + unconfigure while frozen;
	 * resume: GET_DESCRIPTOR (connected) before the thaw; host stalls */
	int s1[] = { 1, 4, 5, 3, 4, 5, 6, 0, 2, 1, 7, 4, 5 };
	int s1b[] = { 1, 4, 5, 3, 4, 5, 6, 0, 2, 1, 7, 4, 5, 3, 4, 5 };
	/* S10: a send fails, a setter races between send and commit */
	int s10a[] = { 1, 8, 4, 5, 4, 5 };		/* CONNECTED fails once, re-run sends it */
	int s10b[] = { 1, 4, 3, 5, 4, 5 };		/* configured set between send and commit */
	int s10c[] = { 1, 4, 5, 3, 8, 4, 0, 5, 4, 5 };	/* CONFIGURED fails, then disconnect races */
	int s10d[] = { 8, 3, 1, 4, 0, 5, 4, 5 };	/* CONNECTED fails, CONFIGURED sent, disconnect races */
	int ops[7], n, total = 0, bad = 0, old_bad = 0;
	struct m g;

	T(seq_ok(s1, 13, 0), "S1 interleaving: view must become CONNECTED");
	T(!seq_ok(s1, 13, 1), "pre-r9 logic must fail the S1 interleaving");
	T(seq_ok(s1b, 16, 0), "S1 then a successful enumeration: CONFIGURED");
	T(seq_ok(s10a, 6, 0), "S10: a failed send is retried");
	T(seq_ok(s10b, 6, 0), "S10: a setter between send and commit");
	T(seq_ok(s10c, 10, 0), "S10: failure plus a racing disconnect");
	T(seq_ok(s10d, 8, 0), "S10: a later success in a failed run counts (found exhaustively)");
	/* give up after ANDROID_UEV_RETRIES + 1 failed runs, resync at the next change */
	memset(&g, 0, sizeof(g));
	op(&g, 1);
	for (int i = 0; i <= ANDROID_UEV_RETRIES; i++) {
		op(&g, 8); op(&g, 4); op(&g, 5);
	}
	T(g.gaveup && !g.pending && g.view == V_DISC, "gave up after %d failed runs", ANDROID_UEV_RETRIES + 1);
	op(&g, 3);	/* the next change */
	op(&g, 4); op(&g, 5);
	T(!g.gaveup && g.view == V_CFG && g.sw_connected && g.sw_configured, "the next change resyncs");
	/* r10: the reported state after a run follows the last successful send */
	{
		bool c = true, f = true;
		android_uevent_reported(ANDROID_UEV_CONNECTED, &c, &f);
		T(c && !f, "reported after CONNECTED");
		android_uevent_reported(ANDROID_UEV_CONFIGURED, &c, &f);
		T(c && f, "reported after CONFIGURED");
		android_uevent_reported(0, &c, &f);
		T(c && f, "nothing sent: unchanged");
		android_uevent_reported(ANDROID_UEV_DISCONNECTED, &c, &f);
		T(!c && !f, "reported after DISCONNECTED");
	}
	/* plan cases (unchanged from r9) */
	{
		bool c, f;
		c = true; f = true;
		T(android_uevent_plan(true, false, &c, &f) == ANDROID_UEV_CONNECTED && c && !f, "CFG -> CONN");
		c = false; f = false;
		T(android_uevent_plan(true, true, &c, &f) == (ANDROID_UEV_CONNECTED | ANDROID_UEV_CONFIGURED), "DISC -> CFG");
		c = true; f = true;
		T(android_uevent_plan(false, false, &c, &f) == ANDROID_UEV_DISCONNECTED, "CFG -> DISC");
		c = false; f = false;
		T(android_uevent_plan(false, true, &c, &f) == 0, "stale configured while reported disconnected");
		c = true; f = true;
		T(android_uevent_plan(true, true, &c, &f) == ANDROID_UEV_CONFIGURED, "CFG -> CFG: CONFIGURED again");
	}
	for (n = 1; n <= 7; n++) {
		long lim = 1;
		for (int i = 0; i < n; i++)
			lim *= 9;
		for (long x = 0; x < lim; x++) {
			long y = x;
			for (int i = 0; i < n; i++) { ops[i] = (int)(y % 9); y /= 9; }
			total++;
			if (!seq_ok(ops, n, 0)) bad++;
		}
	}
	/* the pre-r9 logic over the failure-free operations (0..7 without 5) */
	for (n = 1; n <= 7; n++) {
		static const int map[] = { 0, 1, 2, 3, 4, 6, 7 };
		long lim = 1;
		for (int i = 0; i < n; i++)
			lim *= 7;
		for (long x = 0; x < lim; x++) {
			long y = x;
			for (int i = 0; i < n; i++) { ops[i] = map[y % 7]; y /= 7; }
			if (!seq_ok(ops, n, 1)) old_bad++;
		}
	}
	checks++;
	if (bad) { fails++; printf("FAIL exhaustive: %d of %d sequences break the invariant\n", bad, total); }
	printf("exhaustive: %d sequences (with failures and racing setters), r10 violations %d; pre-r9 logic violations %d\n",
	       total, bad, old_bad);
	T(old_bad > 0, "the pre-r9 logic has violations");
	srand(10);
	for (int r = 0; r < 2000000; r++) {
		int len = 1 + rand() % 40, rops[40];
		for (int i = 0; i < len; i++)
			rops[i] = rand() % 9;
		if (!seq_ok(rops, len, 0)) { T(0, "random sequence %d", r); break; }
	}
	checks++;
	printf("android-uevent-test: %d checks, %d failures\n", checks, fails);
	return fails ? 1 : 0;
}
