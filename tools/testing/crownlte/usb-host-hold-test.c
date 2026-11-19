// SPDX-License-Identifier: GPL-2.0
/*
 * Host test of include/soc/samsung/exynos9810-usb-host-hold.h (r10): the
 * invariant after every step of every sequence of up to 7 events
 * (exhaustive) and of 2,000,000 random sequences; take/release on each
 * named event; the charger classes on every BC_STATUS value.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "exynos9810-usb-host-hold.h"

static int checks, fails;
#define T(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* events: 0 activity, 1 disconnect, 2 poll host (0x81), 3 poll CDP (0x82), 4 poll no VBUS (0x00),
 * 5 poll DCP (0x83), 6 poll Samsung 2A (0x89), 7 poll fail, 8 poll off, 9 poll on, 10 poll type 0 (0x80) */
static const int pbc[] = { 0, 0, 0x81, 0x82, 0x00, 0x83, 0x89, -1, 0, 0, 0x80 };
#define NEV 11

static int step(struct e9810_hold *h, int e)
{
	switch (e) {
	case 0: return e9810_hold_activity(h, true);
	case 1: return e9810_hold_activity(h, false);
	case 8: return e9810_hold_poll_on(h, false);
	case 9: return e9810_hold_poll_on(h, true);
	default: return e9810_hold_poll(h, pbc[e]);
	}
}

static int inv(const struct e9810_hold *h)
{
	return !h->held || (h->poll_on && h->bc_valid && e9810_hold_bc_ok(h->bc) &&
			    h->activity && h->fails < E9810_HOLD_FAIL_MAX);
}

static int seq_ok(const int *ev, int n)
{
	struct e9810_hold h;
	int held = 0;

	memset(&h, 0, sizeof(h));
	for (int i = 0; i < n; i++) {
		int a = step(&h, ev[i]);

		if (a == E9810_HOLD_TAKE) { if (held) return 0; held = 1; }
		if (a == E9810_HOLD_RELEASE) { if (!held) return 0; held = 0; }
		if (held != h.held || !inv(&h))
			return 0;
	}
	return 1;
}

int main(void)
{
	struct e9810_hold h;
	int ev[7], bad = 0, total = 0;

	/* charger classes (4.9 max77705-muic.c:1595-1612) */
	for (int bc = 0; bc < 256; bc++)
		T(e9810_hold_bc_ok((unsigned char)bc) == ((bc & 0x80) && (bc & 3) != 3 && !(bc & 0x38)), "bc_ok %#x", bc);
	/* named flows */
	memset(&h, 0, sizeof(h));
	T(e9810_hold_poll_on(&h, true) == E9810_HOLD_NONE, "poll on");
	T(e9810_hold_poll(&h, 0x81) == E9810_HOLD_NONE, "VBUS without activity: no take");
	T(e9810_hold_activity(&h, true) == E9810_HOLD_TAKE && h.held, "first setup takes");
	T(e9810_hold_activity(&h, true) == E9810_HOLD_NONE && h.held, "more setups: nothing");
	T(e9810_hold_activity(&h, false) == E9810_HOLD_RELEASE && !h.held, "disconnect releases");
	T(e9810_hold_activity(&h, true) == E9810_HOLD_TAKE, "re-enumeration takes");
	T(e9810_hold_poll(&h, 0x00) == E9810_HOLD_RELEASE && !h.activity, "unplug (no VBUS) releases");
	T(e9810_hold_poll(&h, 0x81) == E9810_HOLD_NONE, "VBUS back: no take until a setup");
	T(e9810_hold_activity(&h, true) == E9810_HOLD_TAKE, "setup takes");
	T(e9810_hold_poll(&h, 0x83) == E9810_HOLD_RELEASE, "DCP releases");
	T(e9810_hold_poll(&h, 0x89) == E9810_HOLD_NONE && e9810_hold_activity(&h, true) == E9810_HOLD_NONE, "Samsung 2A: activity refused");
	memset(&h, 0, sizeof(h));
	e9810_hold_poll_on(&h, true);
	T(e9810_hold_activity(&h, true) == E9810_HOLD_NONE, "setup before any read: deferred");
	T(e9810_hold_poll(&h, 0x81) == E9810_HOLD_TAKE, "the next good read takes");
	for (int i = 1; i < E9810_HOLD_FAIL_MAX; i++)
		T(e9810_hold_poll(&h, -5) == E9810_HOLD_NONE && h.held, "read failure %d: kept", i);
	T(e9810_hold_poll(&h, -5) == E9810_HOLD_RELEASE, "failure %d: stale hold released", E9810_HOLD_FAIL_MAX);
	T(e9810_hold_poll(&h, 0x81) == E9810_HOLD_TAKE, "reads back, activity still seen: taken again");
	T(e9810_hold_poll_on(&h, false) == E9810_HOLD_RELEASE, "poll disabled releases");
	T(e9810_hold_activity(&h, true) == E9810_HOLD_NONE, "no take while the poll is off");
	T(e9810_hold_poll_on(&h, true) == E9810_HOLD_NONE && e9810_hold_poll(&h, 0x82) == E9810_HOLD_TAKE, "re-enabled: next read takes");
	/* exhaustive up to 7 events */
	for (int n = 1; n <= 7; n++) {
		long lim = 1;
		for (int i = 0; i < n; i++)
			lim *= NEV;
		for (long x = 0; x < lim; x++) {
			long y = x;
			for (int i = 0; i < n; i++) { ev[i] = (int)(y % NEV); y /= NEV; }
			total++;
			bad += !seq_ok(ev, n);
		}
	}
	checks++;
	if (bad) { fails++; printf("FAIL exhaustive: %d of %d\n", bad, total); }
	printf("exhaustive: %d sequences, %d violations\n", total, bad);
	srand(10);
	for (int r = 0; r < 2000000; r++) {
		int len = 1 + rand() % 40, rev[40];
		for (int i = 0; i < len; i++)
			rev[i] = rand() % NEV;
		if (!seq_ok(rev, len)) { T(0, "random %d", r); break; }
	}
	checks++;
	printf("usb-host-hold-test: %d checks, %d failures\n", checks, fails);
	return fails ? 1 : 0;
}
