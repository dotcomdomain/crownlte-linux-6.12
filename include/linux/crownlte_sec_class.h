/* SPDX-License-Identifier: GPL-2.0 */
/* Minimal Samsung "sec" class for crownlte, see drivers/soc/samsung/crownlte-sec-class.c */
#ifndef __LINUX_CROWNLTE_SEC_CLASS_H
#define __LINUX_CROWNLTE_SEC_CLASS_H

#include <linux/err.h>

struct attribute_group;
struct device;

#ifdef CONFIG_CROWNLTE_SEC_CLASS
struct device *crownlte_sec_device_create(struct device *parent, void *drvdata,
					  const struct attribute_group **groups,
					  const char *name);
void crownlte_sec_device_destroy(struct device *dev);
#else
static inline struct device *
crownlte_sec_device_create(struct device *parent, void *drvdata,
			   const struct attribute_group **groups,
			   const char *name)
{
	return ERR_PTR(-ENODEV);
}
static inline void crownlte_sec_device_destroy(struct device *dev) { }
#endif

#endif /* __LINUX_CROWNLTE_SEC_CLASS_H */
