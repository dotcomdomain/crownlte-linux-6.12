#ifndef __SSP_FACTORY_LIGHT_COLORID_H__

#define __SSP_FACTORY_LIGHT_COLORID_H__

#include "../ssp.h"

/*
 * crownlte S2: 4.9 read the panel colour id from
 * /sys/class/lcd/panel/window_type and kept the predefined coefficients
 * in /efs/FactoryApp/{version,predefine<id>} (written by the kernel).
 * 6.12 does no kernel file I/O: the coefficients come from the in-kernel
 * table below, which is exactly what 4.9 wrote into those files.
 */

#define COLOR_NUM			2
#define COLOR_NUM_MAX		16

#define COLOR_ID_VERSION_FILE_LENGTH		35

#define COLOR_ID_PREDEFINED_FILE_LENGTH		65

#define COLOR_ID_IDS_LENGTH					20

#define COLOR_ID_PREDEFINED_FILENAME_LENGTH	30

#define WRITE_ALL_DATA_NUMBER				12

ssize_t light_hiddendhole_check_coef_show(struct device *dev, struct device_attribute *attr, char *buf);
ssize_t light_hiddendhole_check_coef_store(struct device *dev, struct device_attribute *attr,
		const char *buf, size_t size);

#endif
