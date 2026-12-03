// SPDX-License-Identifier: GPL-2.0
/*
 * Haptic motor state to the sensor hub (crownlte S3, sensors-s3.md).
 *
 * 4.9 (ssp_motorcallback.c, ssp_dev.c:579-620, sec_haptic.c:77-81): the
 * haptic driver calls setSensorCallback(on, duration) when the vibrator
 * starts (only for >= 20 ms) or stops (only if it was reported running);
 * a work sends MSG2SSP_AP_MCU_SET_MOTOR_STATUS (1 byte: 1 start, 0 stop)
 * so the hub's motion algorithms can ignore the vibration.
 *
 * The 4.9 glue had a NULL dereference when the haptic driver called before
 * the hub probe (and setMotorCallback() inverted its own NULL check). Here
 * the hub registers itself under a spinlock at the end of its probe and
 * unregisters (then drains the work) at teardown, so a call before, after
 * or during either is a no-op. Callable from any context. 6.12 has no
 * crownlte haptic driver yet: until one calls setSensorCallback() nothing
 * is sent.
 */
#include <linux/kernel.h>
#include <linux/export.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>
#include <linux/ssp_motorcallback.h>
#include "ssp.h"
#include <soc/samsung/crownlte_loglimit.h>

static DEFINE_SPINLOCK(ssp_motor_lock);
static struct ssp_data *ssp_motor_data;	/* NULL: no hub to tell */

void setSensorCallback(bool flag, int duration)
{
	struct ssp_data *data;
	unsigned long flags;

	spin_lock_irqsave(&ssp_motor_lock, flags);
	data = ssp_motor_data;
	if (data && ((flag && duration >= 20) || (!flag && data->motor_state))) {
		data->motor_state = flag;
		queue_work(data->ssp_motor_wq, &data->work_ssp_motor);
	}
	spin_unlock_irqrestore(&ssp_motor_lock, flags);
}
EXPORT_SYMBOL_GPL(setSensorCallback);

/* integration-9 (int8 loglimit rule): one per vibration; the first 32 at info */
static struct crownlte_loglimit ssp_motor_ll =
	CROWNLTE_LOGLIMIT_INIT("SSP motor state updates", 32);

void ssp_motor_work_func(struct work_struct *work)
{
	struct ssp_data *data = container_of(work, struct ssp_data,
					     work_ssp_motor);
	int ret = send_motor_state(data);

	if (ret < 0 || crownlte_loglimit(&ssp_motor_ll))	/* failures always */
		pr_info("[SSP] %s : Motor state %d, ret %d\n", __func__,
			READ_ONCE(data->motor_state), ret);
	else
		pr_debug("[SSP] %s : Motor state %d, ret %d\n", __func__,
			 READ_ONCE(data->motor_state), ret);
}

void ssp_motor_register(struct ssp_data *data)
{
	unsigned long flags;

	spin_lock_irqsave(&ssp_motor_lock, flags);
	data->motor_state = 0;
	ssp_motor_data = data;
	spin_unlock_irqrestore(&ssp_motor_lock, flags);
	pr_info("[SSP]: motor callback registered (setSensorCallback)\n");
}

/* teardown: no new work after this, the queued one drained */
void ssp_motor_unregister(struct ssp_data *data)
{
	unsigned long flags;

	spin_lock_irqsave(&ssp_motor_lock, flags);
	if (ssp_motor_data == data)
		ssp_motor_data = NULL;
	spin_unlock_irqrestore(&ssp_motor_lock, flags);
	cancel_work_sync(&data->work_ssp_motor);
}
