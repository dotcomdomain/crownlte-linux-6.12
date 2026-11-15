/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte: the one owner of the PCAL6524 GPIO expander at 0x22
 * (drivers/soc/samsung/crownlte-pcal6524.c). Consumers (Bluetooth BT_REG_ON,
 * NFC VEN/FIRM) claim allowlisted pins and drive them only through this API;
 * there is no gpiochip, so nothing else (userspace included) can write it.
 */
#ifndef __SOC_SAMSUNG_CROWNLTE_PCAL6524_H
#define __SOC_SAMSUNG_CROWNLTE_PCAL6524_H

#include <linux/err.h>
#include <linux/types.h>

struct device;
struct crownlte_exp;

enum crownlte_exp_dir {
	CROWNLTE_EXP_DIR_KEEP,		/* change the output level only */
	CROWNLTE_EXP_DIR_OUTPUT,	/* and make the pin an output */
};

struct crownlte_exp_pin_info {
	bool usable;		/* allowlisted, not refused at probe, expander not unsafe */
	bool unsafe;		/* the expander is latched unsafe (no writes until reboot) */
	bool refused;		/* this pin was refused at probe (anomaly) */
	bool uncertain;		/* a write to this pin may or may not have taken effect */
	bool output;		/* expected direction */
	bool out;		/* expected output level */
	bool in_at_probe;	/* input level in the probe baseline */
};

#if IS_ENABLED(CONFIG_CROWNLTE_PCAL6524)
struct crownlte_exp *devm_crownlte_exp_get(struct device *dev, const char *prop);
int crownlte_exp_claim(struct crownlte_exp *e, unsigned int pin, const char *who);
void crownlte_exp_pin_info(struct crownlte_exp *e, unsigned int pin,
			   struct crownlte_exp_pin_info *info);
int crownlte_exp_set(struct crownlte_exp *e, unsigned int pin, bool level,
		     enum crownlte_exp_dir dir, const char *tag,
		     void (*pre_write)(void *ctx), void *ctx);
int crownlte_exp_read_level(struct crownlte_exp *e, unsigned int pin, bool *level);
int crownlte_exp_check(struct crownlte_exp *e, const char *tag);
const char *crownlte_exp_name(struct crownlte_exp *e);
#else
static inline struct crownlte_exp *devm_crownlte_exp_get(struct device *dev,
							 const char *prop)
{
	return ERR_PTR(-ENODEV);
}
static inline int crownlte_exp_claim(struct crownlte_exp *e, unsigned int pin,
				     const char *who) { return -ENODEV; }
static inline void crownlte_exp_pin_info(struct crownlte_exp *e, unsigned int pin,
					 struct crownlte_exp_pin_info *info)
{
	*info = (struct crownlte_exp_pin_info){ .unsafe = true };
}
static inline int crownlte_exp_set(struct crownlte_exp *e, unsigned int pin,
				   bool level, enum crownlte_exp_dir dir,
				   const char *tag, void (*pre_write)(void *ctx),
				   void *ctx) { return -ENODEV; }
static inline int crownlte_exp_read_level(struct crownlte_exp *e,
					  unsigned int pin, bool *level) { return -ENODEV; }
static inline int crownlte_exp_check(struct crownlte_exp *e, const char *tag)
{
	return -ENODEV;
}
static inline const char *crownlte_exp_name(struct crownlte_exp *e) { return "none"; }
#endif

#endif
