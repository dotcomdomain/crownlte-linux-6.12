/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte r10 (owner design): the "max77705-usb-host" wakeup hold, 4.9
 * dwc3-otg parity, as a pure state machine (host-tested by
 * tools/testing/crownlte/usb-host-hold-test.sh). The MUIC driver runs it
 * under its host spinlock and turns TAKE/RELEASE into __pm_stay_awake() /
 * __pm_relax().
 *
 * TAKE is driven by real host activity: e9810_hold_activity(h, true) for
 * every control request the gadget receives (composite_setup() ->
 * __android_set_connected(true); 4.9 records the enumeration at its
 * CONNECTED uevent, drivers/usb/gadget/configfs.c:1715-1724), taken at once
 * when the last BC_STATUS read shows VBUS and no charger class, else at the
 * next poll that does (the caller kicks the poll). A powered port that never
 * talks, a PC that is off and Samsung/Apple charger signatures never send a
 * setup; a charger class also refuses the take explicitly.
 *
 * RELEASE: the gadget disconnects (activity false), the poll sees no VBUS or
 * a charger class (4.9 max77705-muic.c:1595-1612: CHGTYP DCP, or PRCHGTYP
 * 1..5 with USB/CDP = UNOFFICIAL_CHARGER), E9810_HOLD_FAIL_MAX consecutive
 * failed BC_STATUS reads (a stale hold is bounded), the poll disabled
 * (poll_ms 0) or stopped (remove/shutdown). Re-enabling the poll re-arms:
 * the next read and the next host activity take it again.
 *
 * Invariant: held => poll on, the last read valid with VBUS and no charger
 * class, host activity seen since, fewer than E9810_HOLD_FAIL_MAX failed
 * reads in a row.
 */
#ifndef _SOC_SAMSUNG_EXYNOS9810_USB_HOST_HOLD_H
#define _SOC_SAMSUNG_EXYNOS9810_USB_HOST_HOLD_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#endif

#define E9810_HOLD_VBUSDET	0x80
#define E9810_HOLD_PRCHGTYP	0x38	/* bits 5:3 */
#define E9810_HOLD_CHGTYP	0x03	/* 3 = DCP */
#define E9810_HOLD_FAIL_MAX	5

enum { E9810_HOLD_NONE, E9810_HOLD_TAKE, E9810_HOLD_RELEASE };

struct e9810_hold {
	bool held, activity, bc_valid, poll_on;
	unsigned char bc;		/* last valid BC_STATUS */
	unsigned int fails;		/* failed reads in a row */
};

/* 4.9 charger classes: DCP, or a Samsung/Apple proprietary signature */
static inline bool e9810_hold_charger(unsigned char bc)
{
	return (bc & E9810_HOLD_CHGTYP) == 3 || (bc & E9810_HOLD_PRCHGTYP);
}

/* VBUS present and not a charger: a host session may hold */
static inline bool e9810_hold_bc_ok(unsigned char bc)
{
	return (bc & E9810_HOLD_VBUSDET) && !e9810_hold_charger(bc);
}

static inline int e9810_hold_release(struct e9810_hold *h)
{
	if (!h->held)
		return E9810_HOLD_NONE;
	h->held = false;
	return E9810_HOLD_RELEASE;
}

static inline int e9810_hold_try_take(struct e9810_hold *h)
{
	if (h->held || !h->activity || !h->poll_on || !h->bc_valid ||
	    !e9810_hold_bc_ok(h->bc) || h->fails >= E9810_HOLD_FAIL_MAX)
		return E9810_HOLD_NONE;
	h->held = true;
	return E9810_HOLD_TAKE;
}

/* the gadget got a control request (true) or disconnected (false) */
static inline int e9810_hold_activity(struct e9810_hold *h, bool connected)
{
	if (!connected) {
		h->activity = false;
		return e9810_hold_release(h);
	}
	h->activity = true;
	return e9810_hold_try_take(h);
}

/* a BC_STATUS poll: @bc the value, or < 0 when the read failed */
static inline int e9810_hold_poll(struct e9810_hold *h, int bc)
{
	if (bc < 0) {
		if (h->fails < E9810_HOLD_FAIL_MAX)
			h->fails++;
		return h->fails >= E9810_HOLD_FAIL_MAX ? e9810_hold_release(h) : E9810_HOLD_NONE;
	}
	h->fails = 0;
	h->bc_valid = true;
	h->bc = (unsigned char)bc;
	if (!e9810_hold_bc_ok(h->bc)) {
		h->activity = false;	/* no VBUS or a charger: the session is over */
		return e9810_hold_release(h);
	}
	return e9810_hold_try_take(h);
}

/* the poll turned on (poll_ms > 0) or off (poll_ms 0, stopped) */
static inline int e9810_hold_poll_on(struct e9810_hold *h, bool on)
{
	h->poll_on = on;
	if (on)
		return E9810_HOLD_NONE;
	h->bc_valid = false;	/* nothing reads BC_STATUS any more */
	return e9810_hold_release(h);
}
#endif
