// SPDX-License-Identifier: GPL-2.0
/*
 * crownlte hw1: the 4.9 hall sysfs nodes on top of gpio-keys.
 *
 * The cover sensors are gpio-keys instances in the DT (input "hall",
 * SW_LID; input "certify_hall", SW_MACHINE_COVER; see
 * exynos9810-crownlte-hw1-input.dtsi). 4.9 hall.c/certify_hall.c also
 * exported, with CONFIG_HALL_NEW_NODE=y:
 *   /sys/class/sec/hall_ic/hall_detect          "OPEN" / "CLOSE"
 *   /sys/class/sec/hall_ic/certify_hall_detect  "OPEN" / "CLOSE"
 * which the vendor sensors HAL (sensors.sensorhub.so, HallIC_Sensor,
 * "com.samsung.sensor.hallIC") reads. This input handler attaches to those
 * two input devices, opens them (so gpio-keys reports the current state,
 * as 4.9 read the GPIO at probe) and answers from the switch state kept by
 * the input core. It also attaches to "gpio_keys" and, for each of the
 * three inputs, prints one "hw1 selftest:" line with the state reported at
 * the first open. It touches no hardware.
 */

#include <linux/crownlte_sec_class.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/input.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>

static DEFINE_MUTEX(hs_lock);
static struct input_handle *hs_hall;		/* input "hall" */
static struct input_handle *hs_certify;		/* input "certify_hall" */
static struct input_handle *hs_keys;		/* input "gpio_keys" */
static struct device *hs_dev;

static ssize_t hs_show(char *buf, struct input_handle **slot, unsigned int code)
{
	bool set;

	mutex_lock(&hs_lock);
	if (!*slot) {
		mutex_unlock(&hs_lock);
		return -ENODEV;
	}
	set = test_bit(code, (*slot)->dev->sw);
	mutex_unlock(&hs_lock);
	return sysfs_emit(buf, "%s\n", set ? "CLOSE" : "OPEN");
}

/* SW_LID = 1: flip cover closed (4.9 HALL_EVENT_REVERSE) */
static ssize_t hall_detect_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	return hs_show(buf, &hs_hall, SW_LID);
}
static DEVICE_ATTR_RO(hall_detect);

/* SW_MACHINE_COVER = 1: certify cover attached, 4.9 printed "CLOSE" */
static ssize_t certify_hall_detect_show(struct device *dev,
					struct device_attribute *attr, char *buf)
{
	return hs_show(buf, &hs_certify, SW_MACHINE_COVER);
}
static DEVICE_ATTR_RO(certify_hall_detect);

static struct attribute *hs_attrs[] = {
	&dev_attr_hall_detect.attr,
	&dev_attr_certify_hall_detect.attr,
	NULL,
};
ATTRIBUTE_GROUPS(hs);

static struct input_handle **hs_slot(struct input_dev *dev)
{
	if (!dev->name)
		return NULL;
	if (!strcmp(dev->name, "hall") && test_bit(SW_LID, dev->swbit))
		return &hs_hall;
	if (!strcmp(dev->name, "certify_hall") &&
	    test_bit(SW_MACHINE_COVER, dev->swbit))
		return &hs_certify;
	if (!strcmp(dev->name, "gpio_keys") && test_bit(KEY_POWER, dev->keybit))
		return &hs_keys;
	return NULL;
}

static const char *hs_key(struct input_dev *dev, unsigned int code)
{
	if (!test_bit(code, dev->keybit))
		return "missing";
	return test_bit(code, dev->key) ? "pressed" : "released";
}

/* one line per input, from the state gpio-keys reported at the first open */
static void hs_selftest(struct input_handle **slot, struct input_dev *dev)
{
	if (slot == &hs_hall) {
		pr_info("hw1 selftest: hall PASS input=hall flip=%s\n",
			test_bit(SW_LID, dev->sw) ? "CLOSE" : "OPEN");
	} else if (slot == &hs_certify) {
		pr_info("hw1 selftest: certify_hall PASS input=certify_hall cover=%s\n",
			test_bit(SW_MACHINE_COVER, dev->sw) ? "CLOSE" : "OPEN");
	} else {
		bool all = test_bit(KEY_POWER, dev->keybit) &&
			   test_bit(KEY_VOLUMEUP, dev->keybit) &&
			   test_bit(KEY_VOLUMEDOWN, dev->keybit) &&
			   test_bit(703, dev->keybit);	/* KEY_WINK (Bixby) */

		pr_info("hw1 selftest: keys %s input=gpio_keys power=%s volup=%s voldown=%s bixby=%s\n",
			all ? "PASS" : "FAIL", hs_key(dev, KEY_POWER),
			hs_key(dev, KEY_VOLUMEUP), hs_key(dev, KEY_VOLUMEDOWN),
			hs_key(dev, 703));
	}
}

static bool hs_match(struct input_handler *handler, struct input_dev *dev)
{
	return hs_slot(dev) != NULL;
}

static int hs_connect(struct input_handler *handler, struct input_dev *dev,
		      const struct input_device_id *id)
{
	struct input_handle **slot = hs_slot(dev);
	struct input_handle *h;
	int ret;

	if (!slot)
		return -ENODEV;
	h = kzalloc(sizeof(*h), GFP_KERNEL);
	if (!h)
		return -ENOMEM;
	h->dev = dev;
	h->handler = handler;
	h->name = "crownlte-hall-sysfs";

	ret = input_register_handle(h);
	if (ret)
		goto err_free;
	/* the first open makes gpio-keys report the current switch state */
	ret = input_open_device(h);
	if (ret)
		goto err_unregister;

	mutex_lock(&hs_lock);
	if (*slot) {
		mutex_unlock(&hs_lock);
		ret = -EBUSY;	/* a second device with the same name */
		goto err_close;
	}
	*slot = h;
	mutex_unlock(&hs_lock);
	hs_selftest(slot, dev);
	return 0;

err_close:
	input_close_device(h);
err_unregister:
	input_unregister_handle(h);
err_free:
	kfree(h);
	return ret;
}

static void hs_disconnect(struct input_handle *h)
{
	mutex_lock(&hs_lock);
	if (hs_hall == h)
		hs_hall = NULL;
	if (hs_certify == h)
		hs_certify = NULL;
	if (hs_keys == h)
		hs_keys = NULL;
	mutex_unlock(&hs_lock);
	input_close_device(h);
	input_unregister_handle(h);
	kfree(h);
}

static const struct input_device_id hs_ids[] = {
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT,
		.evbit = { BIT_MASK(EV_SW) },
	},
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT,
		.evbit = { BIT_MASK(EV_KEY) },
	},
	{ },
};

static struct input_handler hs_handler = {
	.match = hs_match,
	.connect = hs_connect,
	.disconnect = hs_disconnect,
	.name = "crownlte-hall-sysfs",
	.id_table = hs_ids,
};

static int __init hs_init(void)
{
	int ret;

	hs_dev = crownlte_sec_device_create(NULL, NULL, hs_groups, "hall_ic");
	if (IS_ERR(hs_dev)) {
		pr_err("crownlte-hall-sysfs: /sys/class/sec/hall_ic: %ld\n",
		       PTR_ERR(hs_dev));
		return PTR_ERR(hs_dev);
	}
	ret = input_register_handler(&hs_handler);
	if (ret) {
		crownlte_sec_device_destroy(hs_dev);
		hs_dev = NULL;
		pr_err("crownlte-hall-sysfs: input handler: %d\n", ret);
	}
	return ret;
}
late_initcall(hs_init);
