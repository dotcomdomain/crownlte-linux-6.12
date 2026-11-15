/* int13-fix B1: the 0x66 owner API, implemented by model.c on the simulated bus */
#include "kshim.h"
#ifndef EPROBE_DEFER
#define EPROBE_DEFER 517
#endif
bool crownlte_max77705_pmic_present(void);
int crownlte_max77705_pmic_id(u8 *id, u8 *rev);
int crownlte_max77705_pmic_read(u8 reg, u8 *val);
int crownlte_max77705_pmic_usbc_irq_mask(u8 mask, u8 val, u8 *before, u8 *after);
