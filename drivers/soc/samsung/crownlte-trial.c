// SPDX-License-Identifier: GPL-2.0
/*
 * crownlte integration-11: one timed trial at a time
 * (include/soc/samsung/crownlte-trial.h). Documentation/crownlte/
 * integration-11.md section 4.
 */

#include <linux/compiler.h>
#include <linux/export.h>
#include <linux/spinlock.h>
#include <soc/samsung/crownlte-trial.h>

static DEFINE_SPINLOCK(ct_lock);
static const char *ct_holder;

bool crownlte_trial_claim(const char *who)
{
	bool ok;

	spin_lock(&ct_lock);
	ok = !ct_holder || ct_holder == who;
	if (ok)
		WRITE_ONCE(ct_holder, who);
	spin_unlock(&ct_lock);
	return ok;
}
EXPORT_SYMBOL_GPL(crownlte_trial_claim);

void crownlte_trial_release(const char *who)
{
	spin_lock(&ct_lock);
	if (ct_holder == who)
		WRITE_ONCE(ct_holder, NULL);
	spin_unlock(&ct_lock);
}
EXPORT_SYMBOL_GPL(crownlte_trial_release);

const char *crownlte_trial_holder(void)
{
	return READ_ONCE(ct_holder);
}
EXPORT_SYMBOL_GPL(crownlte_trial_holder);
