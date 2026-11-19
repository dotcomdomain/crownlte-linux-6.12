// SPDX-License-Identifier: GPL-2.0
/*
 * Host test of android_uevent_plan() / android_uevent_reported() and of
 * android_work()'s commit and queueing rules (drivers/usb/gadget/
 * android_configfs_uevent_state.h; r9 Sol R1-S1, r10 Sol R2-S10, r11 Sol
 * R3-S14/S19). A model of:
 *  - the setters: queue the work only on a change, and (r11) only while the
 *    device exists (opts->dev, under opts_lock);
 *  - the work in two phases (plan + send; then the reported state follows
 *    the last successful send), with setters racing between the phases, a
 *    freeze holding the queued work until the thaw (system_freezable_wq) and
 *    send failures; r11: a failure is not retried, the next change resends;
 *  - android_device_destroy(): opts->dev cleared, then cancel_work_sync()
 *    (a pending work dropped, a running one finished);
 *  - user space's view (the last USB_STATE it got).
 * Invariants: the reported state is always what user space last got; with
 * no work pending or running and no send failed since the last change, the
 * view equals the gadget state; after the teardown no work is pending or
 * running, ever (the r10 retry, queued from a running work that the
 * teardown's flush_work() waited for, ran on the freed gadget). Checked on
 * every sequence of up to 7 of the 10 operations (exhaustive), 2,000,000
 * random ones and named cases; the pre-r9 logic must fail Sol R1-S1 and
 * the r10 retry logic must fail the teardown.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "android_configfs_uevent_state.h"

static int checks, fails;
#define T(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

enum { V_DISC, V_CONN, V_CFG };
enum { M_R11, M_PRE_R9, M_R10 };
struct m {
	bool connected, configured, sw_connected, sw_configured;
	bool pending, frozen, mid, fail_next, stale, gone;
	unsigned int last, retries;
	int view, mode;
	const char *why;
};

static int eff(const struct m *s)
{
	return !s->connected ? V_DISC : s->configured ? V_CFG : V_CONN;
}

static int rep(const struct m *s)
{
	return !s->sw_connected ? V_DISC : s->sw_configured ? V_CFG : V_CONN;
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

static void queue(struct m *s)
{
	if (s->mode == M_R11 && s->gone)
		return;			/* r11: android_queue_work() needs opts->dev */
	s->pending = true;
}

static void send(struct m *s, int v, unsigned int bit)
{
	if (s->fail_next) {
		s->fail_next = false;
		s->stale = true;
		return;
	}
	s->view = v;
	s->last = bit;
}

static void work_begin(struct m *s)
{
	unsigned int ev;
	bool c, f;

	if (!s->pending || s->frozen || s->mid)
		return;
	s->pending = false;
	if (s->gone)
		return;			/* android_work(): opts->dev NULL, nothing */
	if (s->mode == M_PRE_R9) {
		ev = old_plan(s->connected, s->configured, &s->sw_connected);
	} else {
		c = s->sw_connected;
		f = s->sw_configured;
		ev = android_uevent_plan(s->connected, s->configured, &c, &f);
		s->mid = true;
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
	if (s->mode == M_R10 && s->stale && s->retries < 3) {
		s->retries++;
		s->pending = true;	/* r10: the self-requeue, never gated */
	}
}

static void destroy(struct m *s)
{
	if (s->gone)
		return;
	s->gone = true;			/* opts->dev = NULL under opts_lock */
	if (s->mode == M_R11) {
		s->pending = false;	/* cancel_work_sync(): a pending run dropped ... */
		work_commit(s);		/* ... a running one finished */
	} else {
		if (s->pending && !s->mid)
			s->pending = false;	/* flush_work(): it runs, sees no dev */
		work_commit(s);		/* flush_work() waits for the running one */
	}
}

/* 0/1 set_connected f/t, 2/3 set_configured f/t, 4 work plan+send, 5 work commit,
 * 6 freeze, 7 thaw, 8 the next send fails, 9 teardown */
static void op(struct m *s, int o)
{
	switch (o) {
	case 0: case 1:
		if (s->connected != (o == 1)) { s->connected = o == 1; s->stale = false; queue(s); }
		break;
	case 2: case 3:
		if (s->configured != (o == 3)) { s->configured = o == 3; s->stale = false; queue(s); }
		break;
	case 4: work_begin(s); if (s->mode == M_PRE_R9) s->mid = false; break;
	case 5: work_commit(s); break;
	case 6: s->frozen = true; break;
	case 7: s->frozen = false; break;
	case 8: s->fail_next = true; break;
	case 9: destroy(s); break;
	}
}

static int ok_now(struct m *s)
{
	if (s->gone && (s->pending || s->mid)) { s->why = "work queued or running after the teardown"; return 0; }
	if (s->mode == M_PRE_R9)
		return 1;
	if (!s->mid && rep(s) != s->view) { s->why = "reported state differs from what user space got"; return 0; }
	if (!s->pending && !s->mid && !s->stale && !s->gone && s->view != eff(s)) { s->why = "quiet but wrong view"; return 0; }
	return 1;
}

static int settle_ok(struct m *s)
{
	s->frozen = false;
	s->fail_next = false;
	for (int i = 0; i < 20 && (s->pending || s->mid); i++) {
		work_begin(s);
		work_commit(s);
		if (!ok_now(s))
			return 0;
	}
	if (s->pending || s->mid) { s->why = "work never settles"; return 0; }
	if (!s->stale && !s->gone && s->view != eff(s)) { s->why = "settled to a wrong view"; return 0; }
	return 1;
}

static int seq_ok(const int *ops, int n, int mode, const char **why)
{
	struct m s;

	memset(&s, 0, sizeof(s));
	s.mode = mode;
	s.why = "";
	for (int i = 0; i < n; i++) {
		op(&s, ops[i]);
		if (!ok_now(&s))
			goto bad;
		if (mode == M_PRE_R9 && !s.pending && s.view != eff(&s)) { s.why = "pre-r9 view"; goto bad; }
	}
	if (settle_ok(&s))
		return 1;
bad:
	if (why)
		*why = s.why;
	return 0;
}

int main(void)
{
	/* Sol R1-S1: configured; suspend: disconnect + unconfigure while frozen;
	 * resume: GET_DESCRIPTOR (connected) before the thaw; host stalls */
	int s1[] = { 1, 4, 5, 3, 4, 5, 6, 0, 2, 1, 7, 4, 5 };
	int s1b[] = { 1, 4, 5, 3, 4, 5, 6, 0, 2, 1, 7, 4, 5, 3, 4, 5 };
	/* S10: a setter between send and commit; a failed CONNECTED with a delivered CONFIGURED */
	int s10b[] = { 1, 4, 3, 5, 4, 5 };
	int s10d[] = { 8, 3, 1, 4, 0, 5, 4, 5 };
	/* S14: a send fails while the teardown waits for the running work */
	int s14[] = { 1, 8, 4, 9, 5 };
	/* S14: setters after the teardown */
	int s14b[] = { 1, 4, 5, 9, 0, 3, 1 };
	int ops[7], n, total = 0, bad = 0, pre_bad = 0, r10_bad = 0, shown = 0;
	const char *why = "";
	struct m g;

	T(seq_ok(s1, 13, M_R11, NULL), "S1 interleaving: view must become CONNECTED");
	T(!seq_ok(s1, 13, M_PRE_R9, NULL), "pre-r9 logic must fail the S1 interleaving");
	T(seq_ok(s1b, 16, M_R11, NULL), "S1 then a successful enumeration: CONFIGURED");
	T(seq_ok(s10b, 6, M_R11, NULL), "S10: a setter between send and commit");
	T(seq_ok(s10d, 8, M_R11, NULL), "S10: a later success in a failed run counts");
	T(seq_ok(s14, 5, M_R11, NULL), "S14: failure during the teardown: nothing queued after it");
	T(!seq_ok(s14, 5, M_R10, &why), "S14: the r10 retry queues after the teardown (%s)", why);
	T(seq_ok(s14b, 7, M_R11, NULL), "S14: setters after the teardown queue nothing");
	/* S19: a failed send is not retried; the next state change sends again */
	memset(&g, 0, sizeof(g));
	op(&g, 1); op(&g, 8); op(&g, 4); op(&g, 5);
	T(!g.pending && !g.mid && g.view == V_DISC && !g.sw_connected, "S19: failed CONNECTED: no retry, reported state not advanced");
	op(&g, 3); op(&g, 4); op(&g, 5);
	T(!g.pending && g.view == V_CFG && g.sw_connected && g.sw_configured, "S19: the next change sends CONNECTED and CONFIGURED");
	memset(&g, 0, sizeof(g));
	op(&g, 1); op(&g, 4); op(&g, 5); op(&g, 3); op(&g, 8); op(&g, 4); op(&g, 5);
	T(g.view == V_CONN && g.sw_connected && !g.sw_configured && !g.pending, "S19: failed CONFIGURED: reported stays CONNECTED");
	op(&g, 0); op(&g, 4); op(&g, 5);
	T(g.view == V_DISC && !g.sw_connected, "S19: the next change (disconnect) sends DISCONNECTED");
	/* the reported state after a run follows the last successful send */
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
			lim *= 10;
		for (long x = 0; x < lim; x++) {
			long y = x;
			for (int i = 0; i < n; i++) { ops[i] = (int)(y % 10); y /= 10; }
			total++;
			if (!seq_ok(ops, n, M_R11, &why)) {
				bad++;
				if (shown++ < 3) {
					printf("violation (%s):", why);
					for (int i = 0; i < n; i++)
						printf(" %d", ops[i]);
					printf("\n");
				}
			}
			if (!seq_ok(ops, n, M_R10, &why) && !strcmp(why, "work queued or running after the teardown"))
				r10_bad++;
		}
	}
	/* the pre-r9 logic over the failure- and teardown-free operations */
	for (n = 1; n <= 7; n++) {
		static const int map[] = { 0, 1, 2, 3, 4, 6, 7 };
		long lim = 1;
		for (int i = 0; i < n; i++)
			lim *= 7;
		for (long x = 0; x < lim; x++) {
			long y = x;
			for (int i = 0; i < n; i++) { ops[i] = map[y % 7]; y /= 7; }
			if (!seq_ok(ops, n, M_PRE_R9, NULL)) pre_bad++;
		}
	}
	checks++;
	if (bad) { fails++; printf("FAIL exhaustive: %d of %d sequences break an invariant\n", bad, total); }
	printf("exhaustive: %d sequences (failures, racing setters, teardown), r11 violations %d; r10 retry logic: work after the teardown in %d; pre-r9 logic violations %d\n",
	       total, bad, r10_bad, pre_bad);
	T(r10_bad > 0, "the r10 retry logic has violations");
	T(pre_bad > 0, "the pre-r9 logic has violations");
	srand(11);
	for (int r = 0; r < 2000000; r++) {
		int len = 1 + rand() % 40, rops[40];
		for (int i = 0; i < len; i++)
			rops[i] = rand() % 10;
		if (!seq_ok(rops, len, M_R11, &why)) { T(0, "random sequence %d (%s)", r, why); break; }
	}
	checks++;
	printf("android-uevent-test: %d checks, %d failures\n", checks, fails);
	return fails ? 1 : 0;
}
