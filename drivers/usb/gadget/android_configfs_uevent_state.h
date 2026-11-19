/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte (int16-sleepu-r9, Sol R1-S1): which USB_STATE uevents
 * android_work() sends, as a pure function (host-tested by
 * tools/testing/crownlte/android-uevent-test.sh).
 *
 * The state seen by user space is the last uevent it got: DISCONNECTED,
 * CONNECTED or CONFIGURED. The gadget state is (connected, configured); it
 * maps to DISCONNECTED when not connected, else CONFIGURED when configured,
 * else CONNECTED. The work tracks what it last reported (*sw_connected as
 * before, *sw_configured new) and sends what makes user space match the
 * snapshot, in the original order CONNECTED, CONFIGURED, DISCONNECTED.
 *
 * Before r9 the work tracked only the connection, so CONFIGURED -> CONNECTED
 * (a host that stops after GET_DESCRIPTOR when it re-enumerates after a
 * suspend, with the work deferred past the freeze) sent nothing and user
 * space kept CONFIGURED. Unchanged: CONFIGURED is sent whenever the snapshot
 * is configured (as before); new: a configured flag left over while not
 * connected no longer sends CONFIGURED.
 */
#ifndef _ANDROID_CONFIGFS_UEVENT_STATE_H
#define _ANDROID_CONFIGFS_UEVENT_STATE_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#endif

#define ANDROID_UEV_CONNECTED		0x1
#define ANDROID_UEV_CONFIGURED		0x2
#define ANDROID_UEV_DISCONNECTED	0x4

/* the events to send for the snapshot; updates what was last reported */
static inline unsigned int android_uevent_plan(bool connected, bool configured,
					       bool *sw_connected, bool *sw_configured)
{
	bool cfg = connected && configured;
	unsigned int ev = 0;

	if (connected && !*sw_connected)
		ev |= ANDROID_UEV_CONNECTED;
	if (cfg)
		ev |= ANDROID_UEV_CONFIGURED;
	else if (connected && *sw_connected && *sw_configured)
		ev |= ANDROID_UEV_CONNECTED;	/* CONFIGURED -> CONNECTED */
	if (!connected && *sw_connected)
		ev |= ANDROID_UEV_DISCONNECTED;
	*sw_connected = connected;
	*sw_configured = cfg;
	return ev;
}

/*
 * r10 (Sol R2-S10): what user space has seen after a run is what the last
 * successfully sent uevent says (@last: one ANDROID_UEV_* bit, 0 = none was
 * sent). A failed send changes nothing; a later success in the same run
 * still counts. r11 (Sol R3-S14/S19): no retry; a failure leaves the
 * reported state behind, and the work queued by the next state change
 * sends what is missing.
 */
static inline void android_uevent_reported(unsigned int last, bool *sw_connected,
					   bool *sw_configured)
{
	if (!last)
		return;
	*sw_connected = last != ANDROID_UEV_DISCONNECTED;
	*sw_configured = last == ANDROID_UEV_CONFIGURED;
}
#endif
