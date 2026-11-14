// SPDX-License-Identifier: GPL-2.0
/*
 * Minimal Samsung "sec" device class for the Galaxy Note9 (crownlte).
 *
 * The vendor userspace (lhd, init rc, SELinux genfscon) addresses a few
 * nodes as /sys/class/sec/<name>/...: gps/GPS_PWR_EN/value,
 * sensorhub/mcu_power, sec_barcode_emul/... 4.9 created the class in
 * drivers/base/sec_sysfs.c and exported sec_device_create(); this is the
 * smallest 6.12 equivalent: one class "sec" and a device constructor that
 * takes attribute groups, so attributes exist before the uevent.
 *
 * Nothing here touches hardware.
 */

#include <linux/crownlte_sec_class.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/mutex.h>

static const struct class crownlte_sec_class = {
	.name = "sec",
};

static DEFINE_MUTEX(crownlte_sec_lock);
static int crownlte_sec_state;	/* 0 not tried, 1 registered, <0 error */

static int crownlte_sec_class_get(void)
{
	int ret;

	mutex_lock(&crownlte_sec_lock);
	if (!crownlte_sec_state) {
		ret = class_register(&crownlte_sec_class);
		crownlte_sec_state = ret ? ret : 1;
		if (ret)
			pr_err("crownlte-sec: class \"sec\" registration failed: %d\n",
			       ret);
	}
	ret = crownlte_sec_state < 0 ? crownlte_sec_state : 0;
	mutex_unlock(&crownlte_sec_lock);
	return ret;
}

/**
 * crownlte_sec_device_create - create /sys/class/sec/<name>
 * @parent: parent device (may be NULL)
 * @drvdata: driver data for the new device
 * @groups: attribute groups created before the KOBJ_ADD uevent (may be NULL)
 * @name: device name
 *
 * Return: the device or an ERR_PTR. Release with crownlte_sec_device_destroy().
 */
struct device *crownlte_sec_device_create(struct device *parent, void *drvdata,
					  const struct attribute_group **groups,
					  const char *name)
{
	int ret = crownlte_sec_class_get();

	if (ret)
		return ERR_PTR(ret);
	return device_create_with_groups(&crownlte_sec_class, parent, MKDEV(0, 0),
					 drvdata, groups, "%s", name);
}
EXPORT_SYMBOL_GPL(crownlte_sec_device_create);

void crownlte_sec_device_destroy(struct device *dev)
{
	if (!IS_ERR_OR_NULL(dev))
		device_unregister(dev);
}
EXPORT_SYMBOL_GPL(crownlte_sec_device_destroy);

static int __init crownlte_sec_class_init(void)
{
	return crownlte_sec_class_get();
}
postcore_initcall(crownlte_sec_class_init);
