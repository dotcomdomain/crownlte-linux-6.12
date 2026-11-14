// SPDX-License-Identifier: GPL-2.0
/*
 * Galaxy Note9 (crownlte) BCM47752 GPS_PWR_EN (nSTANDBY) for 6.12.
 *
 * 4.9 reference: drivers/gps/sec_gps_bcm47531.c gps_bcm47531_init():
 * sec_device_create("gps"), GPS_PWR_EN (gpg0-2, DT node "gps", compatible
 * "samsung,exynos54xx-bcm4753", gpios = <&gpg0 2 0>, pinctrl "hub_en")
 * requested, driven 0, gpio_export() + gpio_export_link() so lhd
 * (lhd.conf GpioNStdbyPath) writes /sys/class/sec/gps/GPS_PWR_EN/value.
 *
 * 6.12: a platform driver for the same node. At probe it drives the pin 0,
 * exactly as 4.9. Instead of GPIO_SYSFS links it creates the attribute
 * group "GPS_PWR_EN" with the file "value" on /sys/class/sec/gps, so lhd
 * finds the 4.9 path without global GPIO numbers:
 *  - read-only (no store callback: an open for write fails even after the
 *    vendor rc chmods it) unless the DT has samsung,gps-pwr-en-user-write;
 *  - in-kernel users (the S1 sensor hub self-test) drive the pin only after
 *    crownlte_gps_pwr_en_claim(), which is refused while userspace may
 *    write. Kernel and userspace never drive it both.
 *  - samsung,gps-pwr-en-claimant-gated (sensor hub S2): the file is
 *    writable, but every write goes through the in-kernel claimant (the S2
 *    hub driver): refused unless a claimant holds the pin, and a 1 only
 *    while the claimant allows it (LDO37 on). Each write is logged.
 * release() always leaves the pin at 0 (standby), as found at probe.
 */

#include <linux/crownlte_gps.h>
#include <soc/samsung/crownlte_loglimit.h>
#include <linux/crownlte_sec_class.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/gpio/consumer.h>
#include <linux/kstrtox.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/sysfs.h>

static DEFINE_MUTEX(gps_pwr_lock);
static struct gpio_desc *gps_pwr_en;	/* set once probe succeeded */
static bool gps_pwr_user_write;		/* DT samsung,gps-pwr-en-user-write */
static bool gps_pwr_gated;		/* DT samsung,gps-pwr-en-claimant-gated */
static bool gps_pwr_user_high_ok;	/* claimant allows a userspace 1 */
static const char *gps_pwr_owner;	/* in-kernel claimant, or NULL */

static ssize_t value_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	int v;

	mutex_lock(&gps_pwr_lock);
	v = gps_pwr_en ? gpiod_get_value_cansleep(gps_pwr_en) : -ENODEV;
	mutex_unlock(&gps_pwr_lock);
	return v < 0 ? v : sysfs_emit(buf, "%d\n", v);
}

/* integration-8 r1: lhd writes it at every start; the first 16 at info */
static struct crownlte_loglimit gps_pwr_ll =
	CROWNLTE_LOGLIMIT_INIT("GPS_PWR_EN userspace writes", 16);

static ssize_t value_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	bool on;
	int ret = kstrtobool(buf, &on);

	if (ret)
		return ret;
	mutex_lock(&gps_pwr_lock);
	if (gps_pwr_en && gps_pwr_gated) {
		const char *owner = gps_pwr_owner;

		if (!owner || (on && !gps_pwr_user_high_ok))
			ret = -EPERM;
		else
			gpiod_set_value_cansleep(gps_pwr_en, on);
		mutex_unlock(&gps_pwr_lock);
		if (ret)
			dev_err(dev, "GPS_PWR_EN := %d (userspace) refused: %s\n", on,
				owner ? "claimant does not allow 1 (LDO37 off)" : "no claimant");
		else if (crownlte_loglimit(&gps_pwr_ll))
			dev_info(dev, "GPS_PWR_EN := %d (userspace, via claimant %s)\n",
				 on, owner);
		else
			dev_dbg(dev, "GPS_PWR_EN := %d (userspace, via claimant %s)\n",
				on, owner);
		return ret ? ret : count;
	}
	if (!gps_pwr_en || !gps_pwr_user_write || gps_pwr_owner)
		ret = -EPERM;
	else
		gpiod_set_value_cansleep(gps_pwr_en, on);
	mutex_unlock(&gps_pwr_lock);
	if (ret)
		return ret;
	if (crownlte_loglimit(&gps_pwr_ll))
		dev_info(dev, "GPS_PWR_EN := %d (userspace)\n", on);
	else
		dev_dbg(dev, "GPS_PWR_EN := %d (userspace)\n", on);
	return count;
}

/* Same file name in both groups: "value". Exactly one group is used. */
static struct device_attribute dev_attr_value_ro = __ATTR_RO(value);
static struct device_attribute dev_attr_value_rw = __ATTR_RW(value);

static struct attribute *gps_pwr_ro_attrs[] = { &dev_attr_value_ro.attr, NULL };
static struct attribute *gps_pwr_rw_attrs[] = { &dev_attr_value_rw.attr, NULL };

static const struct attribute_group gps_pwr_ro_group = {
	.name = "GPS_PWR_EN",
	.attrs = gps_pwr_ro_attrs,
};
static const struct attribute_group gps_pwr_rw_group = {
	.name = "GPS_PWR_EN",
	.attrs = gps_pwr_rw_attrs,
};
static const struct attribute_group *gps_pwr_ro_groups[] = { &gps_pwr_ro_group, NULL };
static const struct attribute_group *gps_pwr_rw_groups[] = { &gps_pwr_rw_group, NULL };

int crownlte_gps_pwr_en_claim(const char *who)
{
	int ret = 0;

	mutex_lock(&gps_pwr_lock);
	if (!gps_pwr_en)
		ret = -EPROBE_DEFER;
	else if (gps_pwr_user_write || gps_pwr_owner)
		ret = -EBUSY;
	else
		gps_pwr_owner = who;
	mutex_unlock(&gps_pwr_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(crownlte_gps_pwr_en_claim);

int crownlte_gps_pwr_en_set(const char *who, int value)
{
	int ret = 0;

	mutex_lock(&gps_pwr_lock);
	if (!gps_pwr_en || gps_pwr_owner != who)
		ret = -EPERM;
	else
		gpiod_set_value_cansleep(gps_pwr_en, !!value);
	mutex_unlock(&gps_pwr_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(crownlte_gps_pwr_en_set);

int crownlte_gps_pwr_en_get(void)
{
	int v;

	mutex_lock(&gps_pwr_lock);
	v = gps_pwr_en ? gpiod_get_value_cansleep(gps_pwr_en) : -ENODEV;
	mutex_unlock(&gps_pwr_lock);
	return v;
}
EXPORT_SYMBOL_GPL(crownlte_gps_pwr_en_get);

void crownlte_gps_pwr_en_release(const char *who)
{
	mutex_lock(&gps_pwr_lock);
	if (gps_pwr_en && gps_pwr_owner == who) {
		gpiod_set_value_cansleep(gps_pwr_en, 0);
		gps_pwr_owner = NULL;
		gps_pwr_user_high_ok = false;
	}
	mutex_unlock(&gps_pwr_lock);
}
EXPORT_SYMBOL_GPL(crownlte_gps_pwr_en_release);

int crownlte_gps_pwr_en_user_gate(const char *who, bool allow_high)
{
	int ret = 0;

	mutex_lock(&gps_pwr_lock);
	if (!gps_pwr_en || !gps_pwr_gated || gps_pwr_owner != who)
		ret = -EPERM;
	else
		gps_pwr_user_high_ok = allow_high;
	mutex_unlock(&gps_pwr_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(crownlte_gps_pwr_en_user_gate);

static int gps_bcm47531_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	bool user_write = of_property_read_bool(dev->of_node,
						"samsung,gps-pwr-en-user-write");
	bool gated = of_property_read_bool(dev->of_node,
					   "samsung,gps-pwr-en-claimant-gated");
	struct gpio_desc *gpio;
	struct device *sec;

	/* 4.9: gpio_direction_output(gps_pwr_on, 0) at init */
	gpio = devm_gpiod_get(dev, NULL, GPIOD_OUT_LOW);
	if (IS_ERR(gpio))
		return dev_err_probe(dev, PTR_ERR(gpio), "GPS_PWR_EN gpio\n");
	gpiod_set_consumer_name(gpio, "GPS_PWR_EN");

	if (user_write && gated)
		return dev_err_probe(dev, -EINVAL,
				     "user-write and claimant-gated are exclusive\n");

	mutex_lock(&gps_pwr_lock);
	gps_pwr_user_write = user_write;
	gps_pwr_gated = gated;
	mutex_unlock(&gps_pwr_lock);

	sec = crownlte_sec_device_create(NULL, NULL,
					 user_write || gated ? gps_pwr_rw_groups :
							       gps_pwr_ro_groups,
					 "gps");
	if (IS_ERR(sec))
		return dev_err_probe(dev, PTR_ERR(sec), "sec device \"gps\"\n");
	platform_set_drvdata(pdev, sec);

	mutex_lock(&gps_pwr_lock);
	gps_pwr_en = gpio;
	mutex_unlock(&gps_pwr_lock);

	dev_info(dev, "GPS_PWR_EN driven 0 (standby); /sys/class/sec/gps/GPS_PWR_EN/value %s\n",
		 user_write ? "read-write (userspace owns it)" :
		 gated ? "writable through the in-kernel claimant only" :
			 "read-only (kernel claim only)");
	return 0;
}

static const struct of_device_id gps_bcm47531_of_match[] = {
	{ .compatible = "samsung,exynos54xx-bcm4753" },
	{ }
};
MODULE_DEVICE_TABLE(of, gps_bcm47531_of_match);

static struct platform_driver gps_bcm47531_driver = {
	.driver = {
		.name = "crownlte-gps-bcm47531",
		.of_match_table = gps_bcm47531_of_match,
		.suppress_bind_attrs = true,
	},
	.probe = gps_bcm47531_probe,
};
builtin_platform_driver(gps_bcm47531_driver);
