// SPDX-License-Identifier: GPL-2.0
/*
 * Host test of android_uevent_plan() (drivers/usb/gadget/
 * android_configfs_uevent_state.h, int16-sleepu-r9, Sol R1-S1): a model of
 * the setters (__android_set_connected/configured queue the work only on a
 * change), the work (snapshot, plan, send in order), a freeze that holds the
 * queued work until the thaw (system_freezable_wq), and user space's view
 * (the last USB_STATE it got). Invariant: whenever no work is pending, the
 * view equals the state (DISCONNECTED / CONNECTED / CONFIGURED). Checked on
 * every sequence of up to 8 operations exhaustively, 2,000,000 random ones,
 * the Sol R1-S1 suspend/resume interleaving, and the pre-r9 logic must FAIL
 * that interleaving.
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
	bool pending, frozen;
	int view;
	int old;	/* 1: the pre-r9 work */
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

static void work(struct m *s)
{
	unsigned int ev;

	if (!s->pending || s->frozen)
		return;
	s->pending = false;
	ev = s->old ? old_plan(s->connected, s->configured, &s->sw_connected)
		    : android_uevent_plan(s->connected, s->configured, &s->sw_connected, &s->sw_configured);
	if (ev & ANDROID_UEV_CONNECTED)
		s->view = V_CONN;
	if (ev & ANDROID_UEV_CONFIGURED)
		s->view = V_CFG;
	if (ev & ANDROID_UEV_DISCONNECTED)
		s->view = V_DISC;
}

/* op: 0/1 set_connected false/true, 2/3 set_configured false/true, 4 work, 5 freeze, 6 thaw */
static void op(struct m *s, int o)
{
	switch (o) {
	case 0: case 1:
		if (s->connected != (o == 1)) { s->connected = o == 1; s->pending = true; }
		break;
	case 2: case 3:
		if (s->configured != (o == 3)) { s->configured = o == 3; s->pending = true; }
		break;
	case 4: work(s); break;
	case 5: s->frozen = true; break;
	case 6: s->frozen = false; break;
	}
}

static int settle_ok(struct m *s)
{
	s->frozen = false;
	work(s);
	return !s->pending && s->view == eff(s);
}

static int seq_ok(const int *ops, int n, int old)
{
	struct m s;

	memset(&s, 0, sizeof(s));
	s.old = old;
	for (int i = 0; i < n; i++) {
		op(&s, ops[i]);
		if (!s.pending && s.view != eff(&s))
			return 0;
	}
	return settle_ok(&s);
}

int main(void)
{
	/* Sol R1-S1: configured; suspend: disconnect + unconfigure while frozen;
	 * resume: GET_DESCRIPTOR (connected) before the thaw; host stalls */
	int s1[] = { 1, 4, 3, 4, 5, 0, 2, 1, 6, 4 };
	int s1b[] = { 1, 4, 3, 4, 5, 0, 2, 1, 6, 4, 3, 4 };	/* later enumerates */
	int ops[8], n, total = 0, bad = 0, old_bad = 0;

	T(seq_ok(s1, 10, 0), "S1 interleaving: view must become CONNECTED");
	T(!seq_ok(s1, 10, 1), "pre-r9 logic must fail the S1 interleaving");
	T(seq_ok(s1b, 12, 0), "S1 then a successful enumeration: CONFIGURED");
	/* single plan cases */
	{
		bool c, f;
		c = true; f = true;
		T(android_uevent_plan(true, false, &c, &f) == ANDROID_UEV_CONNECTED && c && !f, "CFG -> CONN");
		c = false; f = false;
		T(android_uevent_plan(true, true, &c, &f) == (ANDROID_UEV_CONNECTED | ANDROID_UEV_CONFIGURED) && c && f, "DISC -> CFG");
		c = true; f = true;
		T(android_uevent_plan(false, false, &c, &f) == ANDROID_UEV_DISCONNECTED && !c && !f, "CFG -> DISC");
		c = true; f = true;
		T(android_uevent_plan(false, true, &c, &f) == ANDROID_UEV_DISCONNECTED && !c && !f, "stale configured, disconnected");
		c = false; f = false;
		T(android_uevent_plan(false, true, &c, &f) == 0, "stale configured while reported disconnected: nothing");
		c = true; f = false;
		T(android_uevent_plan(true, false, &c, &f) == 0, "CONN -> CONN: nothing");
		c = true; f = true;
		T(android_uevent_plan(true, true, &c, &f) == ANDROID_UEV_CONFIGURED, "CFG -> CFG: CONFIGURED again (as before)");
	}
	/* exhaustive: every sequence of 1..8 operations over 7 ops */
	for (n = 1; n <= 8; n++) {
		long lim = 1;
		for (int i = 0; i < n; i++)
			lim *= 7;
		for (long x = 0; x < lim; x++) {
			long y = x;
			for (int i = 0; i < n; i++) { ops[i] = (int)(y % 7); y /= 7; }
			total++;
			if (!seq_ok(ops, n, 0)) bad++;
			if (!seq_ok(ops, n, 1)) old_bad++;
		}
	}
	checks++;
	if (bad) { fails++; printf("FAIL exhaustive: %d of %d sequences break the invariant\n", bad, total); }
	printf("exhaustive: %d sequences, r9 violations %d, pre-r9 violations %d\n", total, bad, old_bad);
	T(old_bad > 0, "the pre-r9 logic has violations");
	/* random long sequences */
	srand(9);
	for (int r = 0; r < 2000000; r++) {
		int len = 1 + rand() % 40, rops[40];
		for (int i = 0; i < len; i++)
			rops[i] = rand() % 7;
		if (!seq_ok(rops, len, 0)) { T(0, "random sequence %d", r); break; }
	}
	checks++;
	printf("android-uevent-test: %d checks, %d failures\n", checks, fails);
	return fails ? 1 : 0;
}
