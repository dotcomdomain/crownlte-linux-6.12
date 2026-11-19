/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte r10/r11 (owner design): the "max77705-usb-host" wakeup hold, 4.9
 * dwc3-otg parity, as a pure state machine (host-tested by
 * tools/testing/crownlte/usb-host-hold-test.sh). The MUIC driver runs it
 * under its host spinlock and turns TAKE/RELEASE into __pm_stay_awake() /
 * __pm_relax().
 *
 * TAKE is driven by real host activity: e9810_hold_activity(h, true) for
 * every control request the gadget receives (composite_setup() ->
 * __android_set_connected(true); 4.9 records the enumeration at its
 * CONNECTED uevent, drivers/usb/gadget/configfs.c:1715-1724), taken at once
 * when the cached BC_STATUS sample is usable, else by the BC_STATUS read
 * that the activity requests (h->kick: the caller polls at once). A
 * powered port that never talks, a PC that is off and charger signatures
 * never send a setup; a charger class or a DCD-timeout port also refuses
 * the take explicitly (4.9 max77705-muic.c:1596-1612: SDP with DCD timeout
 * = TIMEOUT_OPEN; DCP; PRCHGTYP 1..5 with USB/CDP = UNOFFICIAL_CHARGER).
 *
 * r11 (Sol R3-S15): a BC_STATUS read is split in two, the sample
 * (e9810_hold_sample(), before the I2C read: returns the session
 * generation) and the result (e9810_hold_poll(h, gen, bc)). Every activity
 * event (each control request, each gadget disconnect, a bus reset
 * included) advances the generation, so a read started before an attach,
 * or before any later control request, never clears the activity
 * recorded after it:
 * the stale result is dropped (the activity change requested its own read).
 * A disconnect also drops the cached sample: a new cable never takes from
 * the previous cable's read.
 *
 * RELEASE: the gadget disconnects, a current read sees no VBUS, a charger
 * class or a DCD-timeout port (the session is over: the activity is
 * dropped), E9810_HOLD_FAIL_MAX consecutive failed reads (a stale hold is
 * bounded), the poll disabled (poll_ms 0) or stopped (remove/shutdown).
 * Turning the poll on requests a read at once.
 *
 * Invariant: held => poll on, the cached sample valid with VBUS and a
 * possible host session, host activity seen since, fewer than
 * E9810_HOLD_FAIL_MAX failed reads in a row; and the sample was started no
 * earlier than the last activity event.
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
#define E9810_HOLD_DCDTMO	0x04
#define E9810_HOLD_CHGTYP	0x03	/* 1 = SDP, 2 = CDP, 3 = DCP */
#define E9810_HOLD_FAIL_MAX	5

enum { E9810_HOLD_NONE, E9810_HOLD_TAKE, E9810_HOLD_RELEASE };

struct e9810_hold {
	bool held, activity, bc_valid, poll_on;
	bool kick;			/* a read is requested at once */
	unsigned char bc;		/* the cached valid BC_STATUS sample */
	unsigned int fails;		/* failed reads in a row */
	unsigned int gen;		/* activity events (setups, disconnects) */
};

/* 4.9 charger classes: DCP, or a Samsung/Apple proprietary signature */
static inline bool e9810_hold_charger(unsigned char bc)
{
	return (bc & E9810_HOLD_CHGTYP) == 3 || (bc & E9810_HOLD_PRCHGTYP);
}

/* 4.9 TIMEOUT_OPEN: SDP without data contact (a power-only port) */
static inline bool e9810_hold_dcd_open(unsigned char bc)
{
	return (bc & E9810_HOLD_DCDTMO) && (bc & E9810_HOLD_CHGTYP) == 1;
}

/* VBUS present, not a charger, data contact: a host session may hold */
static inline bool e9810_hold_bc_ok(unsigned char bc)
{
	return (bc & E9810_HOLD_VBUSDET) && !e9810_hold_charger(bc) &&
	       !e9810_hold_dcd_open(bc);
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
	int act;

	if (!connected) {
		h->activity = false;
		h->gen++;		/* reads started before this are stale */
		h->bc_valid = false;	/* the next cable needs its own read */
		return e9810_hold_release(h);
	}
	h->activity = true;
	h->gen++;			/* the host talked after any read in flight */
	act = e9810_hold_try_take(h);
	if (!h->held && h->poll_on)
		h->kick = true;		/* no usable sample: read now */
	return act;
}

/* a BC_STATUS read starts: returns the generation to pass to the result */
static inline unsigned int e9810_hold_sample(struct e9810_hold *h)
{
	h->kick = false;
	return h->gen;
}

/* its result: @bc the value, or < 0 when the read failed */
static inline int e9810_hold_poll(struct e9810_hold *h, unsigned int gen, int bc)
{
	/*
	 * Older than an activity change: dropped. That change requested its
	 * own read if the hold needs one (an attach that could not take kicks;
	 * a disconnect needs none).
	 */
	if (gen != h->gen)
		return E9810_HOLD_NONE;
	if (bc < 0) {
		if (h->fails < E9810_HOLD_FAIL_MAX)
			h->fails++;
		return h->fails >= E9810_HOLD_FAIL_MAX ? e9810_hold_release(h) : E9810_HOLD_NONE;
	}
	h->fails = 0;
	h->bc_valid = true;
	h->bc = (unsigned char)bc;
	if (!e9810_hold_bc_ok(h->bc)) {
		h->activity = false;	/* no VBUS, a charger, no data contact: over */
		return e9810_hold_release(h);
	}
	return e9810_hold_try_take(h);
}

/* the poll turned on (poll_ms > 0) or off (poll_ms 0, stopped) */
static inline int e9810_hold_poll_on(struct e9810_hold *h, bool on)
{
	h->poll_on = on;
	if (on) {
		h->kick = true;		/* read at once */
		return E9810_HOLD_NONE;
	}
	h->kick = false;
	h->bc_valid = false;	/* nothing reads BC_STATUS any more */
	return e9810_hold_release(h);
}
#endif
