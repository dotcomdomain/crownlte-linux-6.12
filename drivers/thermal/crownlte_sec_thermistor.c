// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung NTC thermistors on the Exynos 9810 SoC ADC (Galaxy Note9, crownlte).
 *
 * Port of 4.9 drivers/hwmon/sec_thermistor.c with its DT binding
 * ("samsung,sec-thermistor": id, thermistor_name, adc_array, temp_array,
 * io-channels). Per conversion, as 4.9: five raw ADC samples, the largest
 * and the smallest dropped, the rest averaged; then the 4.9 table lookup
 * (binary search, linear interpolation, clamped to the table ends) in
 * 0.1 degC.
 *
 * What it provides:
 *  - a read-only thermal zone named thermistor_name (4.9 names:
 *    sec-ap-thermistor, sec-wf-thermistor, sec-pa-thermistor) in millidegrees
 *    Celsius. No trips and no polling: 4.9 had no thermal action on these
 *    thermistors, so a conversion happens only when the zone is read
 *    (sysfs, the thermal core at registration and after resume).
 *  - with CONFIG_CROWNLTE_SEC_CLASS, the 4.9 sysfs files
 *    /sys/class/sec/<thermistor_name>/{temperature,temp_adc,name}
 *    (temperature in 0.1 degC, temp_adc = averaged raw code).
 *
 * It reads the ADC through IIO only. It writes no register of its own and
 * no PMIC, charger or fuel-gauge register.
 */

#include <linux/crownlte_sec_class.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/iio/consumer.h>
#include <linux/kernel.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/thermal.h>

#define SEC_THERM_SAMPLES	5	/* 4.9 ADC_SAMPLING_CNT */
#define SEC_THERM_MIN_POINTS	2
#define SEC_THERM_MAX_POINTS	256
#define SEC_THERM_ADC_MAX	4095	/* 12-bit SoC ADC */

struct sec_therm_point {
	int adc;
	int temp;		/* 0.1 degC */
};

struct sec_therm {
	struct device *dev;
	const char *name;
	u32 id;
	struct iio_channel *chan;
	struct sec_therm_point *table;
	unsigned int npoints;
	struct thermal_zone_device *tzd;
	struct device *sec_dev;
	bool warned_clamp;
};

/* 4.9 sec_therm_get_adc_data(): trimmed mean of five raw samples */
static int sec_therm_read_adc(struct sec_therm *st, int *adc)
{
	int i, raw, ret, max = 0, min = 0, total = 0;

	for (i = 0; i < SEC_THERM_SAMPLES; i++) {
		ret = iio_read_channel_raw(st->chan, &raw);
		if (ret < 0) {
			dev_err_ratelimited(st->dev, "%s: ADC sample %d failed: %d\n",
					    st->name, i, ret);
			return ret;
		}
		if (raw < 0 || raw > SEC_THERM_ADC_MAX) {
			dev_err_ratelimited(st->dev, "%s: ADC sample %d out of range: %d\n",
					    st->name, i, raw);
			return -ERANGE;
		}
		if (!i) {
			max = raw;
			min = raw;
		} else if (raw > max) {
			max = raw;
		} else if (raw < min) {
			min = raw;
		}
		total += raw;
	}
	*adc = (total - max - min) / (SEC_THERM_SAMPLES - 2);
	return 0;
}

/* 4.9 convert_adc_to_temper(); the table is strictly increasing in adc */
static int sec_therm_adc_to_temp(struct sec_therm *st, int adc)
{
	const struct sec_therm_point *t = st->table;
	int low = 0, high = st->npoints - 1;

	if (adc <= t[low].adc || adc >= t[high].adc) {
		/* at or past a table end: open or shorted NTC, or a real extreme */
		if (!st->warned_clamp) {
			st->warned_clamp = true;
			dev_warn(st->dev, "%s: ADC %d at or outside the table (%d..%d): clamped to %d (0.1 C); NTC open/short? (logged once)\n",
				 st->name, adc, t[low].adc, t[high].adc,
				 adc <= t[low].adc ? t[low].temp : t[high].temp);
		}
		return adc <= t[low].adc ? t[low].temp : t[high].temp;
	}
	while (low <= high) {
		int mid = (low + high) / 2;

		if (t[mid].adc > adc)
			high = mid - 1;
		else if (t[mid].adc < adc)
			low = mid + 1;
		else
			return t[mid].temp;
	}
	/* here low == high + 1 and t[high].adc < adc < t[low].adc */
	return t[high].temp + (t[low].temp - t[high].temp) * (adc - t[high].adc) /
	       (t[low].adc - t[high].adc);
}

static int sec_therm_read_temp(struct sec_therm *st, int *deci, int *adc)
{
	int ret = sec_therm_read_adc(st, adc);

	if (ret)
		return ret;
	*deci = sec_therm_adc_to_temp(st, *adc);
	return 0;
}

static int sec_therm_get_temp(struct thermal_zone_device *tz, int *temp)
{
	struct sec_therm *st = thermal_zone_device_priv(tz);
	int deci, adc, ret;

	ret = sec_therm_read_temp(st, &deci, &adc);
	if (ret)
		return ret;
	*temp = deci * 100;	/* 0.1 degC -> mC */
	return 0;
}

static const struct thermal_zone_device_ops sec_therm_tz_ops = {
	.get_temp = sec_therm_get_temp,
};

/* ---- 4.9 /sys/class/sec/<thermistor_name>/ ---- */

static ssize_t temperature_show(struct device *dev, struct device_attribute *attr,
				char *buf)
{
	struct sec_therm *st = dev_get_drvdata(dev);
	int deci, adc, ret;

	ret = sec_therm_read_temp(st, &deci, &adc);
	if (ret)
		return ret;
	return sysfs_emit(buf, "%d\n", deci);
}
static DEVICE_ATTR_RO(temperature);

static ssize_t temp_adc_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct sec_therm *st = dev_get_drvdata(dev);
	int adc, ret;

	ret = sec_therm_read_adc(st, &adc);
	if (ret)
		return ret;
	return sysfs_emit(buf, "%d\n", adc);
}
static DEVICE_ATTR_RO(temp_adc);

static ssize_t name_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sec_therm *st = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n", st->name);
}
static DEVICE_ATTR_RO(name);

static struct attribute *sec_therm_attrs[] = {
	&dev_attr_temperature.attr,
	&dev_attr_temp_adc.attr,
	&dev_attr_name.attr,
	NULL
};
ATTRIBUTE_GROUPS(sec_therm);

/* ---- probe ---- */

static int sec_therm_parse_table(struct sec_therm *st)
{
	struct device_node *np = st->dev->of_node;
	u32 *adc, *temp;
	int na, nt, i, ret;

	na = of_property_count_u32_elems(np, "adc_array");
	nt = of_property_count_u32_elems(np, "temp_array");
	if (na < 0 || nt < 0)
		return dev_err_probe(st->dev, -ENOENT, "adc_array/temp_array missing\n");
	if (na != nt || na < SEC_THERM_MIN_POINTS || na > SEC_THERM_MAX_POINTS)
		return dev_err_probe(st->dev, -EINVAL,
				     "invalid table lengths adc %d temp %d (2..%d, equal)\n",
				     na, nt, SEC_THERM_MAX_POINTS);

	adc = kcalloc(na, sizeof(*adc), GFP_KERNEL);
	temp = kcalloc(na, sizeof(*temp), GFP_KERNEL);
	st->table = devm_kcalloc(st->dev, na, sizeof(*st->table), GFP_KERNEL);
	if (!adc || !temp || !st->table) {
		ret = -ENOMEM;
		goto out;
	}
	ret = of_property_read_u32_array(np, "adc_array", adc, na);
	if (!ret)
		ret = of_property_read_u32_array(np, "temp_array", temp, na);
	if (ret) {
		dev_err(st->dev, "table read failed: %d\n", ret);
		goto out;
	}
	for (i = 0; i < na; i++) {
		st->table[i].adc = (int)adc[i];
		st->table[i].temp = (s32)temp[i];	/* 4.9: negative as u32 */
		if (adc[i] > SEC_THERM_ADC_MAX ||
		    st->table[i].temp < -500 || st->table[i].temp > 2000 ||
		    (i && st->table[i].adc <= st->table[i - 1].adc)) {
			dev_err(st->dev, "table entry %d (adc %u, temp %d) invalid: adc must rise strictly within 0..%d, temp -50..200 C\n",
				i, adc[i], st->table[i].temp, SEC_THERM_ADC_MAX);
			ret = -EINVAL;
			goto out;
		}
	}
	st->npoints = na;
out:
	kfree(adc);
	kfree(temp);
	return ret;
}

static void sec_therm_tz_unregister(void *data)
{
	thermal_zone_device_unregister(data);
}

static void sec_therm_sec_destroy(void *data)
{
	crownlte_sec_device_destroy(data);
}

static int sec_therm_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct thermal_zone_params tzp = { .no_hwmon = true };
	struct thermal_zone_device *other;
	struct sec_therm *st;
	int ret, adc = 0, deci = 0;

	st = devm_kzalloc(dev, sizeof(*st), GFP_KERNEL);
	if (!st)
		return -ENOMEM;
	st->dev = dev;

	if (of_property_read_u32(np, "id", &st->id))
		return dev_err_probe(dev, -EINVAL, "missing id\n");
	if (of_property_read_string(np, "thermistor_name", &st->name) || !st->name[0])
		return dev_err_probe(dev, -EINVAL, "missing thermistor_name\n");
	if (strlen(st->name) >= THERMAL_NAME_LENGTH)
		return dev_err_probe(dev, -EINVAL, "thermistor_name %s longer than %d\n",
				     st->name, THERMAL_NAME_LENGTH - 1);
	ret = sec_therm_parse_table(st);
	if (ret)
		return ret;

	st->chan = devm_iio_channel_get(dev, NULL);
	if (IS_ERR(st->chan))
		return dev_err_probe(dev, PTR_ERR(st->chan), "%s: no ADC channel\n", st->name);

	/* the vendor thermal HAL links zones by type: a duplicate would break that */
	other = thermal_zone_get_zone_by_name(st->name);
	if (!IS_ERR(other) || PTR_ERR(other) == -EEXIST)
		return dev_err_probe(dev, -EEXIST, "a thermal zone named %s already exists\n",
				     st->name);

	st->tzd = thermal_tripless_zone_device_register(st->name, st, &sec_therm_tz_ops, &tzp);
	if (IS_ERR(st->tzd))
		return dev_err_probe(dev, PTR_ERR(st->tzd), "%s: thermal zone registration failed\n",
				     st->name);
	ret = devm_add_action_or_reset(dev, sec_therm_tz_unregister, st->tzd);
	if (ret)
		return ret;
	ret = thermal_zone_device_enable(st->tzd);
	if (ret)
		return dev_err_probe(dev, ret, "%s: thermal zone enable failed\n", st->name);

	if (IS_ENABLED(CONFIG_CROWNLTE_SEC_CLASS)) {
		st->sec_dev = crownlte_sec_device_create(dev, st, sec_therm_groups, st->name);
		if (IS_ERR(st->sec_dev)) {
			dev_warn(dev, "%s: /sys/class/sec/%s not created: %ld\n", st->name,
				 st->name, PTR_ERR(st->sec_dev));
			st->sec_dev = NULL;
		} else {
			ret = devm_add_action_or_reset(dev, sec_therm_sec_destroy, st->sec_dev);
			if (ret)
				return ret;
		}
	}
	platform_set_drvdata(pdev, st);

	ret = sec_therm_read_temp(st, &deci, &adc);
	if (ret)
		dev_err(dev, "%s (id %u): thermal_zone%d registered, first read FAILED: %d\n",
			st->name, st->id, thermal_zone_device_id(st->tzd), ret);
	else
		dev_info(dev, "%s (id %u): thermal_zone%d, %u-point table, adc %d = %s%d.%d C%s\n",
			 st->name, st->id, thermal_zone_device_id(st->tzd), st->npoints,
			 adc, deci < 0 ? "-" : "", abs(deci) / 10, abs(deci) % 10,
			 st->sec_dev ? ", /sys/class/sec" : "");
	return 0;
}

static const struct of_device_id sec_therm_match[] = {
	{ .compatible = "samsung,sec-thermistor" },
	{ }
};
MODULE_DEVICE_TABLE(of, sec_therm_match);

static struct platform_driver sec_therm_driver = {
	.probe = sec_therm_probe,
	.driver = {
		.name = "crownlte-sec-thermistor",
		.of_match_table = sec_therm_match,
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(sec_therm_driver);

MODULE_DESCRIPTION("crownlte Samsung NTC thermistors (4.9 sec_thermistor) as thermal zones");
MODULE_LICENSE("GPL");
