// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright 2011-2024 Google LLC
 */
#include "android_configfs_uevent.h"
#include "android_configfs_uevent_state.h"
#include <linux/crownlte_trial_wakeup.h>
#include <linux/soc/samsung/exynos9810-max77705-muic.h>
#include <linux/suspend.h>
#include <linux/device.h>
#include <linux/device/class.h>
#include <linux/err.h>
#include <linux/kdev_t.h>
#include <linux/spinlock.h>

static struct android_uevent_opts *android_opts;

/*
 * crownlte (int16-sleepu-r8): the USB_STATE uevent work runs on the freezable
 * system workqueue. dwc3_gadget_suspend() disconnects the gadget during
 * system suspend (__composite_disconnect() -> android_set_disconnected()),
 * after user space and the freezable workqueues are frozen. On system_wq the
 * work sent "change@/devices/virtual/android_usb/android0 USB_STATE=
 * DISCONNECTED" right then; every EPOLLWAKEUP uevent listener (the health
 * HAL) took a wakeup event and pm_wakeup_pending() aborted the suspend
 * (int16-sleepu-r7: all four attempts). Queued here, the work waits for the
 * thaw after resume and then reports the state as it is by then (CONFIGURED
 * again after the host re-enumerates, or DISCONNECTED if the cable went), as
 * android_work() compares the current state with the last one sent. User
 * space is frozen in that window and could not read the uevent anyway.
 * 4.9 never sent one there: its dwc3-otg wakelock kept the system awake while
 * the gadget was on. Outside a suspend the work runs as before.
 *
 * r11 (Sol R3-S14/S19): queued only with opts_lock held and opts->dev set.
 * android_device_destroy() clears opts->dev under the lock and then
 * cancel_work_sync()s: no work can be queued after that, so none runs on
 * a freed gadget. The work never queues itself.
 */
static DEFINE_SPINLOCK(opts_lock);

static void android_queue_work(struct android_uevent_opts *opts)
{
	lockdep_assert_held(&opts_lock);
	if (opts->dev)
		queue_work(system_freezable_wq, &opts->work);
}

/*
 * crownlte trial (r9, Sol R1-S2; only with DT /chosen
 * crownlte,trial-wakeup-names): one line per USB_STATE uevent sent, with
 * whether a system suspend was in its device phases then. Not behind the
 * netlink log's shared limit, so the run sheet can count them per window.
 */
static void android_trial_mark(const char *what)
{
	if (crownlte_trial_wakeup_names_on())
		pr_info("crownlte trial: android_usb uevent %s sent; during system suspend: %s\n",
			what, pm_suspend_target_state != PM_SUSPEND_ON ? "yes" : "no");
}

static DEFINE_IDA(android_ida);

static void android_work(struct work_struct *data)
{
	struct android_uevent_opts *opts = container_of(data,
			struct android_uevent_opts, work);

	char *disconnected_strs[2] = { "USB_STATE=DISCONNECTED", NULL };
	char *connected_strs[2] = { "USB_STATE=CONNECTED", NULL };
	char *configured_strs[2] = { "USB_STATE=CONFIGURED", NULL };
	unsigned long flags;
	bool disconnected = false;
	bool connected = false;
	bool configured = false;
	bool uevent_sent = false;
	bool new_connected, new_configured;
	unsigned int ev, last = 0;
	struct device *dev;

	/*
	 * I believe locking is important due to the fact that we are checking
	 * several conditions here, and if the state changes after checking one
	 * we could potentially drop a uevent to userspace. Additionally, we
	 * want to prevent teardown until after events are sent.
	 */
	spin_lock_irqsave(&opts_lock, flags);

	/*
	 * If the device does not exist, it means we were torn down after
	 * scheduling this work, but before the work ran, so return to prevent
	 * use after free.
	 */
	if (!opts->dev) {
		spin_unlock_irqrestore(&opts_lock, flags);
		return;
	}

	/*
	 * Cache the dev pointer in the locked area incase it gets cleared by
	 * android_device_destroy() after we release the lock. The call to
	 * flush_work in the cleanup path ensures we finish our work prior to
	 * destroying the dev which we have cached the pointer to. Ideally,
	 * this would be handled differently (using reference counting), but
	 * for now this should work.
	 */
	dev = opts->dev;

	/*
	 * r9 (Sol R1-S1): android_configfs_uevent_state.h. r10 (Sol R2-S10):
	 * planned against copies; what was reported advances per successful
	 * send (android_uevent_reported()). r11 (Sol R3-S14/S19): a failed
	 * send leaves it where it was, so the work queued by the next state
	 * change sends again; no retry from here.
	 */
	new_connected = opts->sw_connected;
	new_configured = opts->sw_configured;
	ev = android_uevent_plan(opts->connected, opts->configured,
				 &new_connected, &new_configured);
	connected = ev & ANDROID_UEV_CONNECTED;
	configured = ev & ANDROID_UEV_CONFIGURED;
	disconnected = ev & ANDROID_UEV_DISCONNECTED;

	spin_unlock_irqrestore(&opts_lock, flags);

	/*
	 * This is an abuse of uevents, however the android userspace parses
	 * the uevent string for information instead of reading the state from
	 * sysfs entries. This is one of several things about this driver which
	 * would need to change to upstream it. In an attempt to keep the
	 * exising userspace api unmodified until either an upstream solution
	 * is implemented or this functionality is otherwise replaced, leave
	 * the pre-existing logic in place.
	 */
	if (connected) {
		if (kobject_uevent_env(&dev->kobj, KOBJ_CHANGE,
				       connected_strs)) {
			dev_err(dev, "Failed to send connected uevent\n");
		} else {
			dev_dbg(dev, "sent uevent %s\n", connected_strs[0]);
			android_trial_mark(connected_strs[0]);
			last = ANDROID_UEV_CONNECTED;
			uevent_sent = true;
		}
	}

	if (configured) {
		if (kobject_uevent_env(&dev->kobj, KOBJ_CHANGE,
					configured_strs)) {
			dev_err(dev, "Failed to send configured uevent\n");
		} else {
			dev_dbg(dev, "sent uevent %s\n", configured_strs[0]);
			android_trial_mark(configured_strs[0]);
			last = ANDROID_UEV_CONFIGURED;
			uevent_sent = true;
		}
	}

	if (disconnected) {
		if (kobject_uevent_env(&dev->kobj, KOBJ_CHANGE,
					disconnected_strs)) {
			dev_err(dev, "Failed to send disconnected uevent\n");
		} else {
			dev_dbg(dev, "sent uevent %s\n", disconnected_strs[0]);
			android_trial_mark(disconnected_strs[0]);
			last = ANDROID_UEV_DISCONNECTED;
			uevent_sent = true;
		}
	}

	/* r10 (Sol R2-S10): what user space got; r11: nothing more on a failure */
	spin_lock_irqsave(&opts_lock, flags);
	android_uevent_reported(last, &opts->sw_connected, &opts->sw_configured);
	spin_unlock_irqrestore(&opts_lock, flags);

	if (!uevent_sent) {
		/*
		 * This is an odd case, but not necessarily an error- the state
		 * of the device may have changed since the work was scheduled,
		 * and if the state changed, there is likely another scheduled
		 *  work which will send a uevent.
		 */
		dev_dbg(dev, "did not send uevent\n");
	}
}

static ssize_t state_show(struct device *pdev,
		struct device_attribute *attr,
		char *buf)
{
	struct android_uevent_opts *opts = dev_get_drvdata(pdev);
	char *state = "DISCONNECTED";

	if (opts->configured)
		state = "CONFIGURED";
	else if (opts->connected)
		state = "CONNECTED";

	return sysfs_emit(buf, "%s\n", state);
}
static DEVICE_ATTR_RO(state);

static struct attribute *android_usb_attrs[] = {
	&dev_attr_state.attr,
	NULL,
};

ATTRIBUTE_GROUPS(android_usb);

static struct class android_usb_class = {
	.name = "android_usb",
	.dev_groups = android_usb_groups,
};

int android_class_create(void)
{
	return class_register(&android_usb_class);
}

void android_class_destroy(void)
{
	class_unregister(&android_usb_class);
}

int android_device_create(struct android_uevent_opts *opts)
{
	unsigned long flags;
	struct device *dev;

	spin_lock_irqsave(&opts_lock, flags);
	INIT_WORK(&opts->work, android_work);

	opts->device_id = ida_alloc(&android_ida, GFP_ATOMIC);
	//Unlock prior to calling device_create() since it may sleep
	spin_unlock_irqrestore(&opts_lock, flags);
	if (opts->device_id < 0)
		return opts->device_id;

	dev = device_create(&android_usb_class, NULL, MKDEV(0, 0),
			       opts, "android%d", opts->device_id);

	spin_lock_irqsave(&opts_lock, flags);
	if (IS_ERR(dev)) {
		ida_free(&android_ida, opts->device_id);
		opts->device_id = -1;
		spin_unlock_irqrestore(&opts_lock, flags);
		return PTR_ERR(dev);
	}
	opts->dev = dev;
	ida_init(&opts->function_ida);
	if (!android_opts)
		android_opts = opts;
	spin_unlock_irqrestore(&opts_lock, flags);

	return 0;
}

void android_device_destroy(struct android_uevent_opts *opts)
{
	unsigned long flags;
	struct device *dev;

	/*
	 * This scheme is used to safely cleanup any remaining work. Once
	 * opts->dev is set to NULL, any newly scheduled work will return
	 * after getting the lock and checking for NULL. Any currently
	 * running work finishes with the cancel_work_sync (the worker caches
	 * opts->dev so it can continue), before we free the device; queueing
	 * needs opts->dev (android_queue_work()), so nothing is queued after.
	 *
	 * Ideally, this cleanup would be handled via reference counting, but
	 * there are nuances around device destroy (or the fact that we are
	 * currently statically allocating opts) which prevent this from
	 * being implemented without a significant refactor.
	 */
	spin_lock_irqsave(&opts_lock, flags);
	dev = opts->dev;
	opts->dev = NULL;
	spin_unlock_irqrestore(&opts_lock, flags);

	/* r11 (Sol R3-S14): nothing can queue it any more (android_queue_work()) */
	cancel_work_sync(&opts->work);

	spin_lock_irqsave(&opts_lock, flags);
	if (opts->device_id >= 0)
		ida_free(&android_ida, opts->device_id);

	/* r12: only this gadget's own pointer (another gadget may own it) */
	if (android_opts == opts)
		android_opts = NULL;
	ida_destroy(&opts->function_ida);
	spin_unlock_irqrestore(&opts_lock, flags);
	/*
	 * r11: sleeps, so not under the spinlock. r12 (Sol R4-S21): every
	 * androidN is created with MKDEV(0, 0), so device_destroy() (a lookup
	 * by devt) could unregister another gadget's device; unregister this
	 * one directly.
	 */
	if (dev)
		device_unregister(dev);
}

void __android_set_connected(struct android_uevent_opts *opts,
		bool connected)
{
	unsigned long flags;

	/*
	 * crownlte r10: host activity for the 4.9 dwc3-otg-style wakeup hold:
	 * every control request (composite_setup()) and every disconnect.
	 */
	exynos9810_max77705_usb_host_activity(connected);

	spin_lock_irqsave(&opts_lock, flags);
	// Don't send the uevent if connected state is not changed
	if (opts->connected != connected) {
		opts->connected = connected;
		android_queue_work(opts);
	}
	spin_unlock_irqrestore(&opts_lock, flags);
}

void __android_set_configured(struct android_uevent_opts *opts,
		bool configured)
{
	unsigned long flags;

	spin_lock_irqsave(&opts_lock, flags);
	// Don't send the uevent if configure state is not changed
	if (opts->configured != configured) {
		opts->configured = configured;
		android_queue_work(opts);
	}
	spin_unlock_irqrestore(&opts_lock, flags);
}

void android_set_connected(struct android_uevent_opts *opts)
{
	__android_set_connected(opts, true);
}

void android_set_disconnected(struct android_uevent_opts *opts)
{
	__android_set_connected(opts, false);
}

void android_set_configured(struct android_uevent_opts *opts)
{
	__android_set_configured(opts, true);
}

void android_set_unconfigured(struct android_uevent_opts *opts)
{
	__android_set_configured(opts, false);
}
