/*
 *  Copyright (C) 2016, Samsung Electronics Co. Ltd. All Rights Reserved.
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 */
#include "light_colorid.h"

enum {
	COLOR_ID_UTYPE = 0,
	COLOR_ID_BLACK = 1,
	COLOR_ID_WHITE = 2,
	COLOR_ID_GOLD = 3,
	COLOR_ID_SILVER = 4,
	COLOR_ID_GREEN = 5,
	COLOR_ID_BLUE = 6,
	COLOR_ID_PINKGOLD = 7,
	COLOR_ID_DEFAULT,
} COLOR_ID_INDEX;

struct light_coef_predefine_item {
	int version;
	int color_id;
	int coef[7];	/* r_coef,g_coef,b_coef,c_coef,dgf,cct_coef,cct_offset */
	unsigned int thresh[2];	/* high,low*/
	unsigned int thresh_alert;	/* high*/
};

#ifdef CONFIG_SENSORS_SSP_GREAT
static const struct light_coef_predefine_item light_coef_predefine_table[COLOR_NUM+1] = {
	{170609,	COLOR_ID_DEFAULT,	{-170, 80, -290, 1000, 2266, 1389, 1372},	{2300, 1000}, 550},
	{170609,	COLOR_ID_UTYPE,		{-170, 80, -290, 1000, 2266, 1389, 1372},	{2300, 1000}, 550},
	{170609,	COLOR_ID_BLACK,		{-170, 80, -290, 1000, 2266, 1389, 1372},	{2300, 1000}, 550},
};
#elif defined(CONFIG_SENSORS_SSP_STAR)
static const struct light_coef_predefine_item light_coef_predefine_table[COLOR_NUM+1] = {
	{181212,	COLOR_ID_DEFAULT,	{-170, 80, -290, 1000, 2266, 1116, 1500},	{2300, 1000}, 550},
	{181212,	COLOR_ID_UTYPE,		{-170, 80, -290, 1000, 2266, 1116, 1500},	{2300, 1000}, 550},
	{181212,	COLOR_ID_BLACK,		{-170, 80, -290, 1000, 2266, 1116, 1500},	{2300, 1000}, 550},
};
#else
static const struct light_coef_predefine_item light_coef_predefine_table[COLOR_NUM+1] = {
	{180509,	COLOR_ID_DEFAULT,	{-170, 80, -290, 1000, 2266, 1112, 1370},	{2300, 1000}, 550},
	{180509,	COLOR_ID_UTYPE,		{-170, 80, -290, 1000, 2266, 1112, 1370},	{2300, 1000}, 550},
	{180509,	COLOR_ID_BLACK,		{-170, 80, -290, 1000, 2266, 1112, 1370},	{2300, 1000}, 550},
};
#endif

/* Color ID functions */

/*
 * crownlte S2: no /efs and no panel colour id. 4.9 used row 0 whenever the
 * id or the predefine file could not be read; on crown every row of the
 * table is identical (version 180509), so this is what 4.9 sent the hub.
 */
static const struct light_coef_predefine_item *light_colorid_entry(void)
{
	return &light_coef_predefine_table[0];
}

int initialize_light_colorid(struct ssp_data *data)
{
	const struct light_coef_predefine_item *e = light_colorid_entry();

	memcpy(data->light_coef, e->coef, sizeof(data->light_coef));

#if defined(CONFIG_SENSORS_SSP_HAECHI)
	data->uProxHiThresh = DEFAULT_HIGH_THRESHOLD;
	data->uProxLoThresh = DEFAULT_LOW_THRESHOLD;
#else
	data->uProxHiThresh = e->thresh[0];
	data->uProxLoThresh = e->thresh[1];
	data->uProxHiThresh_detect = DEFAULT_DETECT_HIGH_THRESHOLD;
	data->uProxLoThresh_detect = DEFAULT_DETECT_LOW_THRESHOLD;
#endif

	data->uProxAlertHiThresh = e->thresh_alert;

	set_light_coef(data);

	pr_info("[SSP] %s - finished: in-kernel predefine table version %d (no /efs, no panel colour id)\n",
		__func__, e->version);

	return 0;
}


/*************************************************************************/
/* Color ID HiddenHole Sysfs                                             */
/*************************************************************************/
ssize_t light_hiddendhole_check_coef_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return snprintf(buf, PAGE_SIZE, "%d", 1);
}
ssize_t light_hiddendhole_check_coef_store(struct device *dev,
	struct device_attribute *attr, const char *buf, size_t size)
{
	struct ssp_data *data = dev_get_drvdata(dev);

	pr_info("[SSP] %s ", __func__);

	if (initialize_light_colorid(data) < 0)
		pr_err("[SSP]: %s - initialize light colorid failed\n", __func__);

	return size;
}

static ssize_t light_hiddendhole_hh_ext_prox_th_show(struct device *dev,
	struct device_attribute *attr, char *buf)
{
	struct ssp_data *data = dev_get_drvdata(dev);

	ssp_dbg("[SSP]: %s - uProxAlertHiThresh = %u\n", __func__, data->uProxAlertHiThresh);
	return snprintf(buf, PAGE_SIZE, "%d", data->uProxAlertHiThresh);
}

/*
 * crownlte S2: hh_ver, hh_write_all_data and hh_is_exist_efs (which wrote
 * or probed /efs) are gone; hh_ext_prox_th is read-only (its store sent a
 * threshold to the hub). hh_check_coef stays: the HAL writes it at start
 * and it (re)sends the light coefficients, a normal-operation command.
 */
static DEVICE_ATTR(hh_check_coef, 0664,
	light_hiddendhole_check_coef_show, light_hiddendhole_check_coef_store);
static DEVICE_ATTR(hh_ext_prox_th, 0444,
	light_hiddendhole_hh_ext_prox_th_show, NULL);

static struct device_attribute *hiddenhole_attrs[] = {
	&dev_attr_hh_check_coef,
	&dev_attr_hh_ext_prox_th,
	NULL,
};

void initialize_hiddenhole_factorytest(struct ssp_data *data)
{
	sensors_register(data->hiddenhole_device, data, hiddenhole_attrs, "hidden_hole");
}

void remove_hiddenhole_factorytest(struct ssp_data *data)
{
	sensors_unregister(data->hiddenhole_device, hiddenhole_attrs);
}
