// SPDX-License-Identifier: GPL-2.0
/*
 * crownlte camera sysfs stub (camera milestone M0).
 *
 * The vendor camera HAL of the Note9 (32-bit libexynoscamera3.so) reads the
 * sensor IDs from /sys/class/camera/{rear,front,secure}/ *_sensorid while the
 * camera provider builds the static camera info. Without them getCameraInfo
 * fails and the provider crashes in a loop. This driver registers the class
 * "camera" with the devices rear, front, flash and secure, all without a
 * parent, so they live in /sys/devices/virtual/camera (the path the vendor
 * SELinux policy labels sysfs_camera), with the files the HAL uses. The
 * sensor IDs come from the samsung,crownlte-camera-sysfs device tree node;
 * the driver binds to nothing else.
 *
 * Nothing here touches hardware: no register, bus, GPIO, regulator, clock,
 * pinctrl, SMC, firmware or file access. The two writable files validate and
 * discard what is written; a torch-on request fails with -EOPNOTSUPP.
 *
 * See Documentation/crownlte/camera-m0.md.
 */

#include <linux/atomic.h>
#include <linux/bitops.h>
#include <linux/device.h>
#include <linux/device/class.h>
#include <linux/kdev_t.h>
#include <linux/kernel.h>
#include <linux/kstrtox.h>
#include <linux/limits.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/pid.h>
#include <linux/platform_device.h>
#include <linux/printk.h>
#include <linux/sched.h>
#include <linux/sysfs.h>

#define CAM_DRV_NAME		"crownlte-camera-sysfs"

enum cam_id_slot {
	CAM_ID_REAR,
	CAM_ID_FRONT,
	CAM_ID_REAR2,
	CAM_ID_SECURE,
	CAM_ID_NUM,
};

static const char * const cam_id_props[CAM_ID_NUM] = {
	[CAM_ID_REAR]	= "samsung,rear-sensor-id",
	[CAM_ID_FRONT]	= "samsung,front-sensor-id",
	[CAM_ID_REAR2]	= "samsung,rear2-sensor-id",
	[CAM_ID_SECURE]	= "samsung,secure-sensor-id",
};

enum cam_attr_index {
	CA_REAR_SENSORID,
	CA_REAR2_SENSORID,
	CA_REAR_CAMFW,
	CA_REAR2_CAMFW,
	CA_SSRM_CAMERA_INFO,
	CA_FRONT_SENSORID,
	CA_FRONT_CAMFW,
	CA_SECURE_SENSORID,
	CA_REAR_FLASH,
	CA_NUM,
};

/**
 * struct cam_attr - one sysfs file
 * @dattr: the device attribute (name, mode, show, store)
 * @id_slot: for a *_sensorid file the &enum cam_id_slot it prints, else -1
 * @text: fixed content of the other files
 */
struct cam_attr {
	struct device_attribute dattr;
	int id_slot;
	const char *text;
};

/**
 * struct crownlte_cam - per-instance state
 * @id: sensor IDs from the device tree, each in 1..INT_MAX
 * @read_logged: attributes whose first read has been logged
 * @log_lines: lines printed by cam_log_first_read() (KUnit counts them)
 */
struct crownlte_cam {
	u32 id[CAM_ID_NUM];
	DECLARE_BITMAP(read_logged, CA_NUM);
	atomic_t log_lines;
};

/*
 * The class name is global, so at most one instance may exist: a second
 * matching node fails to probe instead of colliding on "camera".
 */
static atomic_t cam_claimed = ATOMIC_INIT(0);

static const struct class crownlte_camera_class = {
	.name = "camera",
};

static ssize_t cam_show(struct device *dev, struct device_attribute *da,
			char *buf);
static ssize_t ssrm_camera_info_store(struct device *dev,
				      struct device_attribute *da,
				      const char *buf, size_t count);
static ssize_t rear_flash_store(struct device *dev,
				struct device_attribute *da,
				const char *buf, size_t count);

#define CAM_ID_ATTR(_name, _slot) {					\
	.dattr = __ATTR(_name, 0444, cam_show, NULL),			\
	.id_slot = (_slot),						\
}

#define CAM_TEXT_ATTR(_name, _mode, _store, _text) {			\
	.dattr = __ATTR(_name, _mode, cam_show, _store),		\
	.id_slot = -1,							\
	.text = (_text),						\
}

/*
 * *_camfw: what the 4.9 driver prints when the module ROM/EEPROM version is
 * not valid (fimc-is-sysfs.c, crownlte config: CAMERA_REAR2 and
 * CAMERA_EEPROM_SUPPORT_FRONT set). The HAL only copies this string into
 * its log and EXIF.
 */
#define CAM_REAR_CAMFW_NG	"NULL NG_FWCDFW1CD1CD4\n"
#define CAM_FRONT_CAMFW_NG	"NULL NG_CD3\n"
/*
 * rear_flash read: 4.9 leds-s2mpb02.c prints S2MPB02_TORCH_OUT_I_MAX - 1.
 * Nothing in the vendor partition reads it (camera-m0.md section 2.1).
 */
#define CAM_REAR_FLASH_SHOW	"15\n"

static struct cam_attr cam_attrs[CA_NUM] = {
	[CA_REAR_SENSORID]	= CAM_ID_ATTR(rear_sensorid, CAM_ID_REAR),
	[CA_REAR2_SENSORID]	= CAM_ID_ATTR(rear2_sensorid, CAM_ID_REAR2),
	[CA_REAR_CAMFW]		= CAM_TEXT_ATTR(rear_camfw, 0444, NULL,
						CAM_REAR_CAMFW_NG),
	[CA_REAR2_CAMFW]	= CAM_TEXT_ATTR(rear2_camfw, 0444, NULL,
						CAM_REAR_CAMFW_NG),
	[CA_SSRM_CAMERA_INFO]	= CAM_TEXT_ATTR(ssrm_camera_info, 0644,
						ssrm_camera_info_store, ""),
	[CA_FRONT_SENSORID]	= CAM_ID_ATTR(front_sensorid, CAM_ID_FRONT),
	[CA_FRONT_CAMFW]	= CAM_TEXT_ATTR(front_camfw, 0444, NULL,
						CAM_FRONT_CAMFW_NG),
	[CA_SECURE_SENSORID]	= CAM_ID_ATTR(secure_sensorid, CAM_ID_SECURE),
	[CA_REAR_FLASH]		= CAM_TEXT_ATTR(rear_flash, 0664,
						rear_flash_store,
						CAM_REAR_FLASH_SHOW),
};

static struct attribute *cam_rear_attrs[] = {
	&cam_attrs[CA_REAR_SENSORID].dattr.attr,
	&cam_attrs[CA_REAR2_SENSORID].dattr.attr,
	&cam_attrs[CA_REAR_CAMFW].dattr.attr,
	&cam_attrs[CA_REAR2_CAMFW].dattr.attr,
	&cam_attrs[CA_SSRM_CAMERA_INFO].dattr.attr,
	NULL
};
ATTRIBUTE_GROUPS(cam_rear);

static struct attribute *cam_front_attrs[] = {
	&cam_attrs[CA_FRONT_SENSORID].dattr.attr,
	&cam_attrs[CA_FRONT_CAMFW].dattr.attr,
	NULL
};
ATTRIBUTE_GROUPS(cam_front);

static struct attribute *cam_secure_attrs[] = {
	&cam_attrs[CA_SECURE_SENSORID].dattr.attr,
	NULL
};
ATTRIBUTE_GROUPS(cam_secure);

static struct attribute *cam_flash_attrs[] = {
	&cam_attrs[CA_REAR_FLASH].dattr.attr,
	NULL
};
ATTRIBUTE_GROUPS(cam_flash);

static const struct {
	const char *name;
	const struct attribute_group **groups;
} cam_devs[] = {
	{ "rear",	cam_rear_groups },
	{ "front",	cam_front_groups },
	{ "secure",	cam_secure_groups },
	{ "flash",	cam_flash_groups },
};

static unsigned int cam_attr_index(const struct device_attribute *da)
{
	return container_of(da, struct cam_attr, dattr) - cam_attrs;
}

/* True exactly once per attribute: the caller then logs. */
static bool cam_first(unsigned long *logged, unsigned int idx)
{
	return !test_and_set_bit(idx, logged);
}

/*
 * The one place that prints the first-read line. The KUnit counter goes up
 * only when printk reports that it emitted the line.
 */
static void cam_log_first_read(struct crownlte_cam *cam, struct device *dev,
			       struct device_attribute *da, const char *buf,
			       ssize_t len)
{
	if (pr_info(CAM_DRV_NAME ": first read %s/%s by %s[%d]: \"%*pE\"\n",
		    dev_name(dev), da->attr.name, current->comm,
		    task_pid_nr(current), (int)len, buf) > 0)
		atomic_inc(&cam->log_lines);
}

static ssize_t cam_show(struct device *dev, struct device_attribute *da,
			char *buf)
{
	struct crownlte_cam *cam = dev_get_drvdata(dev);
	const struct cam_attr *ca = container_of(da, struct cam_attr, dattr);
	ssize_t len;

	if (ca->id_slot >= 0)
		len = sysfs_emit(buf, "%d\n", (int)cam->id[ca->id_slot]);
	else
		len = sysfs_emit(buf, "%s", ca->text);

	if (cam_first(cam->read_logged, cam_attr_index(da)))
		cam_log_first_read(cam, dev, da, buf, len);
	return len;
}

/*
 * rear/ssrm_camera_info: the HAL writes the camera state for Samsung's SSRM
 * power manager here (storeSsrmCameraInfo, on stream start/stop). Lineage has
 * no SSRM, so the write is accepted and discarded; a read is empty, as on 4.9
 * with no camera in use.
 */
static ssize_t ssrm_camera_info_store(struct device *dev,
				      struct device_attribute *da,
				      const char *buf, size_t count)
{
	return count;
}

/*
 * flash/rear_flash: "0" (torch off) succeeds, the torch is off. Any other
 * number (torch on, a torch level, factory torch/flash) fails with
 * -EOPNOTSUPP: M0 has no torch. Anything that is not a number fails with
 * -EINVAL. No value reaches hardware.
 */
static ssize_t rear_flash_store(struct device *dev,
				struct device_attribute *da,
				const char *buf, size_t count)
{
	unsigned int val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;
	if (val)
		return -EOPNOTSUPP;
	return count;
}

static int cam_read_ids(struct device *dev, struct crownlte_cam *cam)
{
	unsigned int i;
	int ret;

	for (i = 0; i < CAM_ID_NUM; i++) {
		ret = of_property_read_u32(dev->of_node, cam_id_props[i],
					   &cam->id[i]);
		if (ret) {
			dev_err(dev, "%s: missing or invalid (%d)\n",
				cam_id_props[i], ret);
			return -EINVAL;
		}
		/*
		 * 0 is SENSOR_NAME_NOTHING: the HAL asserts (aborts) on it.
		 * Above INT_MAX the "%d" text would be negative.
		 */
		if (cam->id[i] == 0 || cam->id[i] > INT_MAX) {
			dev_err(dev, "%s: %u out of range 1..%d\n",
				cam_id_props[i], cam->id[i], INT_MAX);
			return -EINVAL;
		}
	}
	return 0;
}

static void cam_release_claim(void *unused)
{
	atomic_set(&cam_claimed, 0);
}

static void cam_class_unregister(void *unused)
{
	class_unregister(&crownlte_camera_class);
}

static void cam_device_unregister(void *cdev)
{
	device_unregister(cdev);
}

static const struct of_device_id crownlte_cam_of_match[] = {
	{ .compatible = "samsung,crownlte-camera-sysfs" },
	{ }
};
MODULE_DEVICE_TABLE(of, crownlte_cam_of_match);

static int crownlte_cam_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct crownlte_cam *cam;
	struct device *cdev;
	unsigned int i;
	int ret;

	/*
	 * DT only: refuse a device that matched by platform name (no OF node,
	 * or software-node properties) or through anything but our compatible.
	 */
	if (!dev->of_node || !of_match_device(crownlte_cam_of_match, dev)) {
		dev_err(dev, "binds only to a samsung,crownlte-camera-sysfs DT node\n");
		return -ENODEV;
	}

	if (atomic_cmpxchg(&cam_claimed, 0, 1)) {
		dev_err(dev, "another instance owns class camera\n");
		return -EBUSY;
	}
	ret = devm_add_action_or_reset(dev, cam_release_claim, NULL);
	if (ret)
		return ret;

	cam = devm_kzalloc(dev, sizeof(*cam), GFP_KERNEL);
	if (!cam)
		return -ENOMEM;

	ret = cam_read_ids(dev, cam);
	if (ret)
		return ret;

	ret = class_register(&crownlte_camera_class);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, cam_class_unregister, NULL);
	if (ret)
		return ret;

	for (i = 0; i < ARRAY_SIZE(cam_devs); i++) {
		/* No parent: /sys/devices/virtual/camera/<name>. No dev_t. */
		cdev = device_create_with_groups(&crownlte_camera_class, NULL,
						 MKDEV(0, 0), cam,
						 cam_devs[i].groups, "%s",
						 cam_devs[i].name);
		if (IS_ERR(cdev))
			return dev_err_probe(dev, PTR_ERR(cdev),
					     "create camera/%s\n",
					     cam_devs[i].name);
		ret = devm_add_action_or_reset(dev, cam_device_unregister,
					       cdev);
		if (ret)
			return ret;
	}

	dev_info(dev,
		 "M0 sysfs stub: rear %u, front %u, rear2 %u, secure %u; no hardware access, torch unsupported\n",
		 cam->id[CAM_ID_REAR], cam->id[CAM_ID_FRONT],
		 cam->id[CAM_ID_REAR2], cam->id[CAM_ID_SECURE]);
	return 0;
}

static struct platform_driver crownlte_cam_driver = {
	.probe = crownlte_cam_probe,
	.driver = {
		.name = CAM_DRV_NAME,
		.of_match_table = crownlte_cam_of_match,
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(crownlte_cam_driver);

#if IS_ENABLED(CONFIG_CROWNLTE_CAMERA_SYSFS_KUNIT_TEST)
#include "crownlte-camera-sysfs-test.c"
#endif

MODULE_DESCRIPTION("crownlte camera sysfs stub (M0, no hardware access)");
MODULE_LICENSE("GPL");
