// SPDX-License-Identifier: GPL-2.0
/*
 * Host test of include/soc/samsung/exynos9810-usb-host-hold.h (r10-r12).
 *
 * A model of the physical side drives the machine: cables plugged and pulled
 * (dwc3 never reports an unplug: no gadget event), a host that resets the
 * bus and sends control requests once it enumerates, and BC_STATUS reads
 * split into their start (the sample: the value is taken from the cable
 * present then, or a failure, or a VBUS dip) and the application of their
 * result, which can happen after any other events (Sol R3-S15); a bus reset
 * (gadget disconnect) and a control request are separate events. Checked
 * after every step:
 *  - TAKE/RELEASE pair up with the held state, and the invariant holds;
 *  - a hold rests on a read started no earlier than the plug whose host
 *    activity it serves (no pre-attach read, no previous cable's read).
 * And after every sequence:
 *  - the requested reads alone (h->kick, what the driver runs at once)
 *    take the hold for an enumerated host;
 *  - one more periodic read then makes held exactly "poll on, an
 *    enumerated host attached" (except a session carried over an unseen
 *    swap to another VBUS port without a charger class whose reads cannot
 *    show the swap).
 * r12b (Sol R5-S25): a swap to a power-only port while the poll is off is
 * no longer a don't-care: it must not hold after the poll is back on.
 * r12 (Sol R4-S22): a slow host whose BC_STATUS reads a DCD timeout (0x85)
 * until its detection settles to 0x81 must hold once it enumerates; a
 * power-only port (0x85, no setups) never holds.
 * Every sequence of up to 7 of the 17 events (exhaustive), 3,000,000 random
 * ones, the named S15 and S22 cases, and the BC classes on all 256 values.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "exynos9810-usb-host-hold.h"

static int checks, fails;
#define T(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* cables: none, SDP host, CDP host, DCP, power-only port (SDP + DCD timeout),
 * Apple 1 A, a port with data contact and no host (a PC that is off), a slow
 * host reading a DCD timeout, the same host once its detection settled */
static const int bcv[] = { 0x00, 0x81, 0x82, 0x83, 0x85, 0x91, 0x81, 0x85, 0x81 };
#define NCABLE 9
#define NEV 17

struct w {
	struct e9810_hold h;
	int cable, held;
	unsigned int serial, act_ser, bc_ser, setups, sset;
	bool host_active, ghost, ghost_dcd, fail_next, reset_seen, dip_next, sdip;
	bool son;	/* a setup since the poll was last turned on or off */
	bool infl;		/* a read in flight */
	unsigned int sgen, sser;
	int sval;
	const char *why;
};

static int is_host(int c)
{
	return c == 1 || c == 2 || c == 7 || c == 8;
}

static int pair(struct w *s, int a)
{
	if (a == E9810_HOLD_TAKE) {
		if (s->held) { s->why = "TAKE while held"; return 0; }
		s->held = 1;
		if (s->bc_ser < s->act_ser) { s->why = "taken on a read older than the activity's plug"; return 0; }
	}
	if (a == E9810_HOLD_RELEASE) {
		if (!s->held) { s->why = "RELEASE while not held"; return 0; }
		s->held = 0;
	}
	return 1;
}

static int act(struct w *s, bool connected)
{
	bool before = s->h.activity;
	int a = e9810_hold_activity(&s->h, connected);

	if (connected && !before)
		s->act_ser = s->serial;
	return pair(s, a);
}

static int start(struct w *s)
{
	if (s->infl)
		return 1;
	s->infl = true;
	s->sgen = e9810_hold_sample(&s->h);
	s->sval = s->fail_next ? -5 : s->dip_next ? 0x00 : bcv[s->cable];
	s->sdip = s->dip_next && !s->fail_next;
	s->fail_next = false;
	s->dip_next = false;
	s->sser = s->serial;
	s->sset = s->setups;
	return 1;
}

static int apply(struct w *s)
{
	bool stale;

	if (!s->infl)
		return 1;
	s->infl = false;
	stale = s->sgen != s->h.gen;
	if (!stale && s->sval >= 0)
		s->bc_ser = s->sser;
	if (s->sdip && s->sset == s->setups)
		s->host_active = false;	/* VBUS absent and no setup since: over until the host talks */
	return pair(s, e9810_hold_poll(&s->h, s->sgen, s->sval));
}

static int step(struct w *s, int e)
{
	switch (e) {
	case 0:
		s->cable = 0;
		s->host_active = false;
		s->reset_seen = false;
		return 1;
	case 1: case 2: case 3: case 4: case 5: case 6: case 7:
		if (s->cable)
			return 1;
		s->cable = e;
		s->serial++;
		s->ghost = s->h.activity;
		/* a DCD-timeout read can only show the swap after a data-contact read */
		s->ghost_dcd = !s->h.bc_valid || !e9810_hold_bc_ok(s->h.bc) || s->infl;
		return 1;
	case 16:	/* the slow host's detection settles: 0x85 -> 0x81, same attachment */
		if (s->cable == 7)
			s->cable = 8;
		return 1;
	case 8:		/* the host resets the bus (composite_reset(): a gadget disconnect) */
		if (!is_host(s->cable))
			return 1;
		s->reset_seen = true;
		s->host_active = false;	/* enumerated again only by its next setup */
		s->ghost = false;
		return act(s, false);
	case 9:		/* the host sends a control request (after its first reset) */
		if (!is_host(s->cable) || !s->reset_seen)
			return 1;
		s->host_active = true;
		s->son = true;
		s->setups++;
		return act(s, true);
	case 10: return start(s);
	case 11: return apply(s);
	case 12:
		if (s->h.poll_on)
			s->son = false;	/* transitions only */
		return pair(s, e9810_hold_poll_on(&s->h, false));
	case 13:
		if (!s->h.poll_on)
			s->son = false;	/* transitions only */
		return pair(s, e9810_hold_poll_on(&s->h, true));
	case 14: s->fail_next = true; return 1;
	case 15: s->dip_next = true; return 1;	/* the next read sees no VBUS (a dip) */
	}
	return 1;
}

static int inv(struct w *s)
{
	const struct e9810_hold *h = &s->h;

	if (s->held != h->held) { s->why = "pairing mirror"; return 0; }
	if (h->held && !(h->poll_on && e9810_hold_usable(h) && h->activity &&
			 h->fails < E9810_HOLD_FAIL_MAX)) { s->why = "invariant"; return 0; }
	return 1;
}

/* the driver runs a requested read at once */
static int kicks(struct w *s)
{
	for (int i = 0; i < 16; i++) {
		if (s->infl) {
			if (!apply(s) || !inv(s))
				return 0;
		} else if (s->h.kick) {
			start(s);
		} else {
			return 1;
		}
	}
	s->why = "requested reads never settle";
	return 0;
}

static int settle(struct w *s)
{
	int want;

	s->fail_next = false;
	s->dip_next = false;
	if (!kicks(s))
		return 0;
	if (s->h.poll_on && s->h.fails == 0 && is_host(s->cable) && s->host_active && !s->h.held &&
	    (s->son || !e9810_hold_dcd_open((unsigned char)bcv[s->cable])) &&
	    s->h.bc_valid && s->h.bc == bcv[s->cable]) {
		s->why = "an enumerated host not held after the requested reads";
		return 0;
	}
	/* one periodic read */
	start(s);
	if (!apply(s) || !inv(s) || !kicks(s))
		return 0;
	if (s->ghost && (e9810_hold_bc_ok((unsigned char)bcv[s->cable]) ||
			 (e9810_hold_dcd_open((unsigned char)bcv[s->cable]) && s->ghost_dcd)))
		return 1;	/* carried over an unseen swap: up to the next unplug/charger read */
	/* S25: a DCD-timeout host needs a setup since the poll was last turned on */
	want = s->h.poll_on && s->h.fails == 0 && is_host(s->cable) && s->host_active &&
	       (s->son || !e9810_hold_dcd_open((unsigned char)bcv[s->cable]));
	if (s->h.held != want) {
		s->why = want ? "should hold" : "should not hold";
		return 0;
	}
	return 1;
}

static const char *seq_why;

static int seq_ok(const int *ev, int n)
{
	struct w s;

	memset(&s, 0, sizeof(s));
	s.why = "";
	for (int i = 0; i < n; i++)
		if (!step(&s, ev[i]) || !inv(&s)) { seq_why = s.why; return 0; }
	if (!settle(&s)) { seq_why = s.why; return 0; }
	return 1;
}

static int poll(struct e9810_hold *h, int bc)
{
	return e9810_hold_poll(h, e9810_hold_sample(h), bc);
}

int main(void)
{
	struct e9810_hold h;
	int ev[7], bad = 0, total = 0, shown = 0;
	unsigned int g;

	for (int bc = 0; bc < 256; bc++)
		T(e9810_hold_bc_ok((unsigned char)bc) == ((bc & 0x80) && (bc & 3) != 3 && !(bc & 0x38) &&
							  !((bc & 4) && (bc & 3) == 1)), "bc_ok %#x", bc);
	/* named flows */
	memset(&h, 0, sizeof(h));
	T(e9810_hold_poll_on(&h, true) == E9810_HOLD_NONE && h.kick, "poll on: a read at once");
	T(poll(&h, 0x81) == E9810_HOLD_NONE && !h.kick, "VBUS without activity: no take");
	T(e9810_hold_activity(&h, true) == E9810_HOLD_TAKE && h.held, "first setup takes");
	T(e9810_hold_activity(&h, true) == E9810_HOLD_NONE && h.held && !h.kick, "more setups: nothing");
	T(e9810_hold_activity(&h, false) == E9810_HOLD_RELEASE && !h.held && !h.bc_valid, "disconnect releases, drops the sample");
	T(e9810_hold_activity(&h, true) == E9810_HOLD_NONE && h.kick, "S15: re-enumeration does not take from the old sample, reads");
	T(poll(&h, 0x81) == E9810_HOLD_TAKE, "the fresh read takes");
	T(poll(&h, 0x00) == E9810_HOLD_RELEASE && !h.activity, "unplug (no VBUS) releases");
	T(poll(&h, 0x85) == E9810_HOLD_NONE && e9810_hold_activity(&h, true) == E9810_HOLD_NONE, "4.9 TIMEOUT_OPEN: power-only port refused");
	T(poll(&h, 0x83) == E9810_HOLD_NONE && !h.activity, "DCP: activity dropped");
	T(poll(&h, 0x89) == E9810_HOLD_NONE && e9810_hold_activity(&h, true) == E9810_HOLD_NONE, "Samsung 2A: activity refused");
	/* S15 (a): a read started before the attach, applied after the host's first setup */
	memset(&h, 0, sizeof(h));
	e9810_hold_poll_on(&h, true);
	g = e9810_hold_sample(&h);			/* reads 0x00: nothing attached yet */
	e9810_hold_activity(&h, false);			/* attach: bus reset */
	T(e9810_hold_activity(&h, true) == E9810_HOLD_NONE && h.kick, "setup before a usable read: read requested");
	T(e9810_hold_poll(&h, g, 0x00) == E9810_HOLD_NONE && h.activity && h.kick, "S15: the pre-attach result is dropped, activity kept, read again");
	T(poll(&h, 0x81) == E9810_HOLD_TAKE, "the fresh read takes");
	for (int i = 1; i < E9810_HOLD_FAIL_MAX; i++)
		T(poll(&h, -5) == E9810_HOLD_NONE && h.held, "read failure %d: kept", i);
	T(poll(&h, -5) == E9810_HOLD_RELEASE, "failure %d: stale hold released", E9810_HOLD_FAIL_MAX);
	T(poll(&h, 0x81) == E9810_HOLD_TAKE, "reads back, activity still seen: taken again");
	g = e9810_hold_sample(&h);
	T(e9810_hold_activity(&h, true) == E9810_HOLD_NONE && e9810_hold_poll(&h, g, 0x81) == E9810_HOLD_NONE && h.held,
	  "a setup while held starts no new session: the read applies");
	T(e9810_hold_poll_on(&h, false) == E9810_HOLD_RELEASE && !h.kick, "poll disabled releases");
	T(e9810_hold_activity(&h, true) == E9810_HOLD_NONE && !h.kick, "no take and no read while the poll is off");
	T(e9810_hold_poll_on(&h, true) == E9810_HOLD_NONE && h.kick && poll(&h, 0x82) == E9810_HOLD_TAKE, "re-enabled: the read at once takes");
	/* S22: a slow host enumerates while BC_STATUS reads a DCD timeout */
	memset(&h, 0, sizeof(h));
	e9810_hold_poll_on(&h, true);
	T(poll(&h, 0x85) == E9810_HOLD_NONE && !h.held, "slow host attached, no setup yet: no hold");
	e9810_hold_activity(&h, false);			/* its bus reset */
	T(e9810_hold_activity(&h, true) == E9810_HOLD_NONE && h.kick, "its first setup: read requested");
	T(poll(&h, 0x85) == E9810_HOLD_TAKE && h.dcd_host, "S22: the first read after enumeration (0x85) takes");
	T(poll(&h, 0x85) == E9810_HOLD_NONE && h.held, "more 0x85 reads: kept");
	T(poll(&h, 0x81) == E9810_HOLD_NONE && h.held && !h.dcd_host, "detection settles to 0x81: kept");
	T(poll(&h, 0x85) == E9810_HOLD_RELEASE && !h.activity, "0x81 -> 0x85: a new attachment (unseen swap): released");
	memset(&h, 0, sizeof(h));
	e9810_hold_poll_on(&h, true);
	T(poll(&h, 0x85) == E9810_HOLD_NONE, "slow host read before its setups");
	T(e9810_hold_activity(&h, true) == E9810_HOLD_NONE && h.kick, "S22: a setup on the cached 0x85: read requested");
	T(poll(&h, 0x85) == E9810_HOLD_TAKE, "S22: the read (0x85 again, same attachment) takes");
	T(e9810_hold_activity(&h, false) == E9810_HOLD_RELEASE && !h.dcd_host, "disconnect ends the override");
	memset(&h, 0, sizeof(h));
	e9810_hold_poll_on(&h, true);
	for (int i = 0; i < 4; i++)
		T(poll(&h, 0x85) == E9810_HOLD_NONE && !h.held && !h.dcd_host, "S22: power-only port, read %d: never held", i);
	/* S25: a PC session, the poll off, swap to a power-only port unseen by dwc3, the poll on */
	memset(&h, 0, sizeof(h));
	e9810_hold_poll_on(&h, true);
	e9810_hold_activity(&h, false);
	e9810_hold_activity(&h, true);
	T(poll(&h, 0x81) == E9810_HOLD_TAKE, "S25: the PC session holds");
	T(e9810_hold_poll_on(&h, false) == E9810_HOLD_RELEASE && h.activity, "S25: poll off releases, the activity stays");
	T(e9810_hold_poll_on(&h, true) == E9810_HOLD_NONE && h.kick, "S25: poll back on: a read at once");
	T(poll(&h, 0x85) == E9810_HOLD_NONE && !h.held && !h.dcd_host, "S25: the power-only port's 0x85 does not take on the PC's old setups");
	for (int i = 0; i < 3; i++)
		T(poll(&h, 0x85) == E9810_HOLD_NONE && !h.held, "S25: power-only port, read %d after poll on: never held", i);
	T(e9810_hold_poll_on(&h, true) == E9810_HOLD_NONE && !h.kick, "poll on while on: no transition");
	memset(&h, 0, sizeof(h));
	e9810_hold_poll_on(&h, true);
	e9810_hold_activity(&h, true);
	T(poll(&h, 0x85) == E9810_HOLD_TAKE, "slow host held");
	e9810_hold_poll_on(&h, false);
	e9810_hold_poll_on(&h, true);
	T(poll(&h, 0x85) == E9810_HOLD_NONE && !h.held, "S25: slow host after poll off/on: no take on old setups");
	T(e9810_hold_activity(&h, true) == E9810_HOLD_NONE && h.kick, "S25: its next setup requests a read");
	T(poll(&h, 0x85) == E9810_HOLD_TAKE, "S25: a fresh setup and a 0x85 read take again");
	/* exhaustive */
	for (int n = 1; n <= 7; n++) {
		long lim = 1;
		for (int i = 0; i < n; i++)
			lim *= NEV;
		for (long x = 0; x < lim; x++) {
			long y = x;
			for (int i = 0; i < n; i++) { ev[i] = (int)(y % NEV); y /= NEV; }
			total++;
			if (!seq_ok(ev, n)) {
				bad++;
				if (shown++ < 3) {
					printf("violation (%s):", seq_why);
					for (int i = 0; i < n; i++)
						printf(" %d", ev[i]);
					printf("\n");
				}
			}
		}
	}
	checks++;
	if (bad) { fails++; printf("FAIL exhaustive: %d of %d\n", bad, total); }
	printf("exhaustive: %d sequences, %d violations\n", total, bad);
	srand(11);
	for (int r = 0; r < 3000000; r++) {
		int len = 1 + rand() % 40, rev[40];
		for (int i = 0; i < len; i++)
			rev[i] = rand() % NEV;
		if (!seq_ok(rev, len)) {
			T(0, "random %d (%s)", r, seq_why);
			for (int i = 0; i < len; i++)
				printf(" %d", rev[i]);
			printf("\n");
			break;
		}
	}
	checks++;
	printf("usb-host-hold-test: %d checks, %d failures\n", checks, fails);
	return fails ? 1 : 0;
}
