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
 * r12 (Sol R4-S22): 4.9 classifies an SDP with a DCD timeout as
 * TIMEOUT_OPEN but keeps the USB path and lets enumeration decide
 * (max77705-muic.c:1401, usb_typec_manager_notifier.c:342 cable_type_check(),
 * :824). Here a DCD-timeout read is overridden (h->dcd_host) by setups on
 * the current attachment: activity seen, and the previous valid read since
 * the last disconnect (bus reset) showed no data contact (none, no VBUS,
 * a charger class or also a DCD timeout). A slow
 * host that enumerates while BC_STATUS still reads a DCD timeout holds;
 * a power-only port never sends a setup and never holds, and a read that
 * changes from data contact to a DCD timeout (a new attachment that dwc3
 * did not report) still ends the session. The override ends with a
 * disconnect, a read with data contact or a read without VBUS or with a
 * charger class, and the poll turned off (r12b).
 *
 * r12b (Sol R5-S25, the poll_ms debug path): turning the poll off drops
 * the cached read but keeps the activity. A PC unplugged and a power-only
 * port plugged while the poll was off (dwc3 missing the disconnect) would
 * then let the PC's old setups override the new port's DCD timeout. The
 * override also needs a setup seen since the poll was last turned on or
 * off (h->fresh; both clear the override). A DCD-timeout read with only
 * older setups refuses (and releases) the hold but keeps the activity: a
 * still-attached slow host holds again at its next setup or at a read with
 * data contact; a power-only port sends no setup and reads no data
 * contact, so it never holds.
 *
 * RELEASE: the gadget disconnects, a current read sees no VBUS, a charger
 * class or a DCD-timeout port (the session is over: the activity is
 * dropped), E9810_HOLD_FAIL_MAX consecutive failed reads (a stale hold is
 * bounded), the poll disabled (poll_ms 0) or stopped (remove/shutdown).
 * Turning the poll on requests a read at once.
 *
 * Invariant: held => poll on, the cached sample usable (VBUS, no charger
 * class, data contact or a DCD timeout overridden by this attachment's
 * setups), host activity seen since, fewer than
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
	bool dcd_host;			/* r12: DCD timeout overridden by setups */
	bool fresh;			/* r12b: a setup since the poll was turned on */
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

/* the cached read allows a hold: data contact, or a DCD timeout overridden */
static inline bool e9810_hold_usable(const struct e9810_hold *h)
{
	return h->bc_valid && (h->bc & E9810_HOLD_VBUSDET) && !e9810_hold_charger(h->bc) &&
	       (!e9810_hold_dcd_open(h->bc) || h->dcd_host);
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
	if (h->held || !h->activity || !h->poll_on || !e9810_hold_usable(h) ||
	    h->fails >= E9810_HOLD_FAIL_MAX)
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
		h->dcd_host = false;
		return e9810_hold_release(h);
	}
	h->activity = true;
	h->fresh = true;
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
	bool wait;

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
	wait = false;
	if (e9810_hold_dcd_open((unsigned char)bc) && (bc & E9810_HOLD_VBUSDET) &&
	    !e9810_hold_charger((unsigned char)bc)) {
		/*
		 * r12 (S22): this attachment's setups override the DCD timeout.
		 * r12b (S25): only setups since the poll was turned on; with
		 * older ones the hold waits (activity kept) for a fresh setup or
		 * a read with data contact.
		 */
		if (h->activity && !(h->bc_valid && e9810_hold_bc_ok(h->bc))) {
			if (h->fresh)
				h->dcd_host = true;
			else
				wait = !h->dcd_host;
		}
	} else {
		h->dcd_host = false;
	}
	h->bc_valid = true;
	h->bc = (unsigned char)bc;
	if (!e9810_hold_usable(h)) {
		/* no VBUS, a charger, no data contact without setups: over */
		if (!wait)
			h->activity = false;
		return e9810_hold_release(h);
	}
	return e9810_hold_try_take(h);
}

/* the poll turned on (poll_ms > 0) or off (poll_ms 0, stopped) */
static inline int e9810_hold_poll_on(struct e9810_hold *h, bool on)
{
	if (h->poll_on == on)
		return E9810_HOLD_NONE;	/* r12b: transitions only (as the driver calls it) */
	h->poll_on = on;
	h->fresh = false;	/* r12b (S25): setups before this do not override a DCD timeout */
	h->dcd_host = false;
	if (on) {
		h->kick = true;		/* read at once */
		return E9810_HOLD_NONE;
	}
	h->kick = false;
	h->bc_valid = false;	/* nothing reads BC_STATUS any more */
	return e9810_hold_release(h);
}
#endif
