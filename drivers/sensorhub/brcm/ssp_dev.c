/*
 *  Copyright (C) 2012, Samsung Electronics Co. Ltd. All Rights Reserved.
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
#include "ssp.h"
#include "crownlte_shub_s2.h"

#define DEBUG

#ifdef CONFIG_HAS_EARLYSUSPEND
static void ssp_early_suspend(struct early_suspend *handler);
static void ssp_late_resume(struct early_suspend *handler);
#endif
#define NORMAL_SENSOR_STATE_K	0x3FEFF

#if defined(CONFIG_MUIC_NOTIFIER)
#endif

#if defined(CONFIG_SSP_MOTOR_CALLBACK)
#include <linux/ssp_motorcallback.h>
#endif

DEFINE_MUTEX(shutdown_lock);
bool ssp_debug_time_flag;

/*
 * S3: SHUB_INT follows the SSP state as on 4.9 (ssp_dev.c:60-66), but the
 * IRQ enable is tracked on its own (shub_int_on) and both change under
 * ssp_state_lock, so concurrent callers (comm_mutex holders, the enable_irq
 * store, lhd's control write) can never unbalance the IRQ depth.
 */
static void ssp_shub_int_set_locked(struct ssp_data *data, bool on)
{
	if (data->irq_shub_int < 0 || data->shub_int_on == on)
		return;
	data->shub_int_on = on;
	if (on)
		enable_irq(data->irq_shub_int);
	else
		disable_irq(data->irq_shub_int);
}

void ssp_enable(struct ssp_data *data, bool enable)
{
	mutex_lock(&data->ssp_state_lock);
	if (enable == !data->bSspShutdown) {
		mutex_unlock(&data->ssp_state_lock);
		return;
	}

	pr_info("[SSP] %s, new enable = %d, old enable = %d\n",
		__func__, enable, !data->bSspShutdown);

#ifdef CONFIG_SENSORS_SSP_HIFI_BATCHING
	ssp_shub_int_set_locked(data, enable);
#endif

	if (enable && data->bSspShutdown)
		data->bSspShutdown = false;
	else if (!enable && !data->bSspShutdown)
		data->bSspShutdown = true;
	mutex_unlock(&data->ssp_state_lock);
}

/*
 * S3: the hub stack is being removed (ssp_bbd_teardown(), SSP already off):
 * SHUB_INT off for good and released.
 */
void ssp_shub_int_release(struct ssp_data *data)
{
	int irq;

	mutex_lock(&data->ssp_state_lock);
	ssp_shub_int_set_locked(data, false);
	irq = data->irq_shub_int;
	data->irq_shub_int = -1;
	mutex_unlock(&data->ssp_state_lock);
	if (irq >= 0) {
		free_irq(irq, data);
		pr_info("[SSP_IRQ]: SHUB_INT irq %d released (hub stack removed)\n", irq);
	}
}

u64 get_current_timestamp(void)
{
	return ktime_get_boottime_ns();
}

/*************************************************************************/
/* initialize sensor hub						 */
/*************************************************************************/

static void initialize_variable(struct ssp_data *data)
{
	int iSensorIndex;

#ifdef CONFIG_SENSORS_SSP_HIFI_BATCHING
	data->cameraGyroSyncMode = false;
	data->ts_stacked_cnt = 0;
	data->ts_stacked_offset = 0;
	data->ts_irq_last = 0ULL;
#endif
	for (iSensorIndex = 0; iSensorIndex < SENSOR_MAX; iSensorIndex++) {
		data->adDelayBuf[iSensorIndex] = DEFAULT_POLLING_DELAY;
		data->batchLatencyBuf[iSensorIndex] = 0;
		data->batchOptBuf[iSensorIndex] = 0;
		data->aiCheckStatus[iSensorIndex] = INITIALIZATION_STATE;
		data->lastTimestamp[iSensorIndex] = 0;
		data->LastSensorTimeforReset[iSensorIndex] = 0;
		data->IsBypassMode[iSensorIndex] = 0;
		data->reportedData[iSensorIndex] = false;
		/* variables for conditional timestamp */
		data->first_sensor_data[iSensorIndex] = true;
	}

	atomic64_set(&data->aSensorEnable, 0);
	data->iLibraryLength = 0;
	data->uSensorState = NORMAL_SENSOR_STATE_K;
	data->uFactoryProxAvg[0] = 0;
	data->uMagCntlRegData = 1;

	data->uResetCnt = 0;
	data->uTimeOutCnt = 0;
	data->uComFailCnt = 0;
	data->uIrqCnt = 0;

	data->bFirstRef = true;
	data->bSspShutdown = true;
	data->bProximityRawEnabled = false;
	data->bGeomagneticRawEnabled = false;
	data->bBarcodeEnabled = false;
	data->bAccelAlert = false;
	data->bTimeSyncing = true;
	data->bHandlingIrq = false;
	data->resetting = false;

	data->accelcal.x = 0;
	data->accelcal.y = 0;
	data->accelcal.z = 0;

	data->gyrocal.x = 0;
	data->gyrocal.y = 0;
	data->gyrocal.z = 0;

	data->magoffset.x = 0;
	data->magoffset.y = 0;
	data->magoffset.z = 0;

	data->iPressureCal = 0;

#ifdef CONFIG_SENSORS_SSP_PROX_FACTORYCAL
	data->uProxCanc = 0;
	data->uProxHiThresh = data->uProxHiThresh_default;
	data->uProxLoThresh = data->uProxLoThresh_default;
#endif
	data->uGyroDps = GYROSCOPE_DPS1000;
	data->uIr_Current = DEFAULT_IR_CURRENT;

	data->mcu_device = NULL;
	data->acc_device = NULL;
	data->gyro_device = NULL;
	data->mag_device = NULL;
	data->prs_device = NULL;
	data->prox_device = NULL;
	data->light_device = NULL;
	data->ges_device = NULL;
	data->thermistor_device = NULL;

#ifdef CONFIG_SENSORS_SSP_LIGHT_COLORID
	data->hiddenhole_device = NULL;
#endif
	data->voice_device = NULL;
	data->bMcuDumpMode = ssp_check_sec_dump_mode();
	INIT_LIST_HEAD(&data->pending_list);

	data->bbd_on_packet_wq =
		create_singlethread_workqueue("ssp_bbd_on_packet_wq");
	INIT_WORK(&data->work_bbd_on_packet, bbd_on_packet_work_func);

	data->bbd_mcu_ready_wq =
		create_singlethread_workqueue("ssp_bbd_mcu_ready_wq");
	INIT_WORK(&data->work_bbd_mcu_ready, bbd_mcu_ready_work_func);

#ifdef SSP_BBD_USE_SEND_WORK
	data->bbd_send_packet_wq =
		create_singlethread_workqueue("ssp_bbd_send_packet_wq");
	INIT_WORK(&data->work_bbd_send_packet, bbd_send_packet_work_func);
#endif	/* SSP_BBD_USE_SEND_WORK  */

	data->step_count_total = 0;
	data->sealevelpressure = 0;

	data->gyro_lib_state = GYRO_CALIBRATION_STATE_NOT_YET;
#ifdef CONFIG_SENSORS_SSP_HIFI_BATCHING
	/* HIFI batching wakeup */
	data->resumeTimestamp = 0;
	data->bIsResumed = false;
	data->bIsReset = false;
#endif
	initialize_function_pointer(data);
	data->uNoRespSensorCnt = 0;
	data->errorCount = 0;
	data->mcuCrashedCnt = 0;
	data->pktErrCnt = 0;
	data->mcuAbnormal = false;
	data->IsMcuCrashed = false;
	data->intendedMcuReset = false;

	data->timestamp_factor = 10; // initialize for 0.1%
	ssp_debug_time_flag = false;
	data->dhrAccelScaleRange = 0;
	data->skipSensorData = 0;
	data->IsGyroselftest = false;
	data->IsVDIS_Enabled = false;
        data->IsAPsuspend = false;
        data->IsNoRespCnt = 0;
}

int initialize_mcu(struct ssp_data *data)
{
	int iRet = 0;

	clean_pending_list(data);

	iRet = get_chipid(data);
	pr_info("[SSP] MCU device ID = %d, reading ID = %d\n", DEVICE_ID, iRet);
	if (iRet != DEVICE_ID) {
		if (iRet < 0) {
			pr_err("[SSP]: %s - MCU is not working : 0x%x\n",
				__func__, iRet);
		} else {
			pr_err("[SSP]: %s - MCU identification failed\n",
				__func__);
			iRet = -ENODEV;
		}
		goto out;
	}

	iRet = set_sensor_position(data);
	if (iRet < 0) {
		pr_err("[SSP]: %s - set_sensor_position failed\n", __func__);
		goto out;
	}

#ifdef CONFIG_SENSORS_MULTIPLE_GLASS_TYPE
	iRet = set_glass_type(data);
	if (iRet < 0) {
		pr_err("[SSP]: %s - set_glass_type failed\n", __func__);
		goto out;
	}
#endif

	/* Hall IC threshold */
	if (data->hall_threshold[0]) {
		iRet = set_hall_threshold(data);
		if (iRet < 0) {
			pr_err("[SSP]: %s - set_hall_threshold failed\n",
				__func__);
			goto out;
		}
	}

	data->uSensorState = get_sensor_scanning_info(data);
	if (data->uSensorState == 0) {
		pr_err("[SSP]: %s - get_sensor_scanning_info failed\n",
			__func__);
		iRet = ERROR;
		goto out;
	}

	if (initialize_magnetic_sensor(data) < 0)
		pr_err("[SSP]: %s - initialize magnetic sensor failed\n",
			__func__);

	if (initialize_thermistor_table(data) < 0)
		pr_err("[SSP]: %s - initialize thermistor table failed\n",
			__func__);

	data->uCurFirmRev = get_firmware_rev(data);
	pr_info("[SSP] MCU Firm Rev : New = %8u\n",
		data->uCurFirmRev);



	data->dhrAccelScaleRange = get_accel_range(data);

/* hoi: il dan mak a */
#ifndef CONFIG_SENSORS_SSP_BBD
	iRet = ssp_send_cmd(data, MSG2SSP_AP_MCU_DUMP_CHECK, 0);
#endif
out:
	return iRet;
}

static bbd_callbacks ssp_bbd_callbacks = {
	.on_packet	   = callback_bbd_on_packet,
	.on_packet_alarm = callback_bbd_on_packet_alarm,
	.on_control	  = callback_bbd_on_control,
	.on_mcu_ready	= callback_bbd_on_mcu_ready,
	.on_mcu_reset	= callback_bbd_on_mcu_reset
};

#ifdef CONFIG_SENSORS_SSP_HIFI_BATCHING
/* HIFI Sensor */
void ssp_reset_batching_resources(struct ssp_data *data)
{
	u64 ts = get_current_timestamp();
	unsigned long flags;

	pr_err("[SSP_RST] reset triggered %lld\n", ts);
	spin_lock_irqsave(&data->ts_lock, flags);	/* S3: vs SHUB_INT */
	data->ts_stacked_cnt = 0;
	/* R1-S4: the whole ring (4.9 cleared only SENSOR_MAX entries) */
	memset(data->ts_index_buffer, 0, sizeof(data->ts_index_buffer));
	spin_unlock_irqrestore(&data->ts_lock, flags);
	data->ts_stacked_offset = 0;
	data->ts_irq_last = 0ULL;
	data->resumeTimestamp = 0;
	data->bIsResumed = false;
	memset(data->ts_prev_index, 0, sizeof(unsigned int)*SENSOR_MAX);
	data->ts_last_enable_cmd_time = 0;
	memset(data->ts_avg_buffer, 0,
		sizeof(u64) * SIZE_MOVING_AVG_BUFFER * SENSOR_MAX);
	memset(data->ts_avg_buffer_cnt, 0, sizeof(u8)*SENSOR_MAX);
	memset(data->ts_avg_buffer_idx, 0, sizeof(u8)*SENSOR_MAX);
	memset(data->ts_avg_buffer_sum, 0, sizeof(u64)*SENSOR_MAX);
	data->bIsReset = true;

	ts = get_current_timestamp();
	pr_err("[SSP_RST] reset finished %lld\n", ts);
}

/* S3: VDIS on/off restarts the SHUB_INT timestamp ring (4.9: unlocked) */
void ssp_ts_stacked_reset(struct ssp_data *data)
{
	unsigned long flags;

	spin_lock_irqsave(&data->ts_lock, flags);
	data->ts_stacked_cnt = 0;
	spin_unlock_irqrestore(&data->ts_lock, flags);
}

irqreturn_t ssp_shub_int_handler(int irq, void *device)
{
	struct ssp_data *data = (struct ssp_data *) device;
	u64 timestamp = get_current_timestamp();

	/* S3: the falling-edge time of each hub sample (VDIS gyro sync) */
	spin_lock(&data->ts_lock);
	data->ts_stacked_cnt = (data->ts_stacked_cnt + 1) % SIZE_TIMESTAMP_BUFFER;
	data->ts_index_buffer[data->ts_stacked_cnt] = timestamp;
	spin_unlock(&data->ts_lock);

	//pr_err("[SSP_IRQ] ts_stacked_cnt %d timestamp %llu\n", data->ts_stacked_cnt, timestamp);
	return IRQ_HANDLED;
}
#endif

static int ssp_parse_dt(struct device *dev, struct ssp_data *data)
{
	struct device_node *np = dev->of_node;
	int errorno = 0;
	u32 len, temp;
	int i;

	data->irq_shub_int = -1;
	if (!np) {
		pr_err("[SSP] NO dt node!!\n");
		return errorno;
	}

	/*
	 * S3: SHUB_INT (gpa4-0, 4.9 ssp-shub-int): the pin group gives it the
	 * EINT function; taken as is, request_irq() relies on that
	 */
	data->shub_int = devm_gpiod_get_optional(dev, "ssp-shub-int", GPIOD_ASIS);
	if (IS_ERR(data->shub_int)) {
		pr_info("[SSPBBD] SHUB INT gpio: %ld\n", PTR_ERR(data->shub_int));
		data->shub_int = NULL;
	}

	/*
	 * crownlte S2: vdd_mcu_1p8 (S2MPS18 LDO37) has no regulator on 6.12;
	 * mcu_power switches it through the ACPM exact-rail policy
	 * (crownlte_shub_s2.c). The name only selects the 4.9 "wait for MCU
	 * init done" path in bbd_mcu_ready_work_func(). No SHUB_EN on crown.
	 */
	data->vdd_mcu_1p8_name = "vdd_mcu_1p8";

	/* 4.9: AP_SLEEP (gpa0-5, DT name ssp-batch-wake-irq) output, init 1 */
	data->ap_sleep = devm_gpiod_get_optional(dev, "ssp-batch-wake-irq",
						 GPIOD_OUT_HIGH);
	if (IS_ERR(data->ap_sleep)) {
		pr_info("[SSPBBD] AP SLEEP gpio: %ld\n", PTR_ERR(data->ap_sleep));
		data->ap_sleep = NULL;
	}
	pr_info("[SSPBBD] AP SLEEP %s\n", data->ap_sleep ? "driven 1" : "absent");

	if (of_property_read_u32(np, "ssp-acc-position", &data->accel_position))
		data->accel_position = 0;
	if (of_property_read_u32(np, "ssp-mag-position", &data->mag_position))
		data->mag_position = 0;

	pr_info("[SSP] acc-posi[%d] mag-posi[%d]\n",
		data->accel_position, data->mag_position);

	/* acc type */
	if (of_property_read_u32(np, "ssp-acc-type", &data->acc_type))
		data->acc_type = 0;
	pr_info("[SSP] acc-type = %d\n", data->acc_type);

	/* mag type */
	if (of_property_read_u32(np, "ssp-mag-type", &data->mag_type))
		data->mag_type = 0;
	pr_info("[SSP] mag-type = %d\n", data->mag_type);

	if (of_property_read_u32(np, "ssp-ap-rev", &data->ap_rev))
		data->ap_rev = 0;

#if defined(CONFIG_SENSORS_SSP_PROX_AUTOCAL_AMS)
#ifndef CONFIG_SENSORS_SSP_LIGHT_COLORID
	if (of_property_read_u32(np, "ssp,prox-hi_thresh",
			&data->uProxHiThresh))
		data->uProxHiThresh = DEFAULT_HIGH_THRESHOLD;

	if (of_property_read_u32(np, "ssp,prox-low_thresh",
			&data->uProxLoThresh))
		data->uProxLoThresh = DEFAULT_LOW_THRESHOLD;

	pr_info("[SSP] hi-thresh[%u] low-thresh[%u]\n",
		data->uProxHiThresh, data->uProxLoThresh);

	if (of_property_read_u32(np, "ssp,prox-detect_hi_thresh",
			&data->uProxHiThresh_detect))
		data->uProxHiThresh_detect = DEFAULT_DETECT_HIGH_THRESHOLD;

	if (of_property_read_u32(np, "ssp,prox-detect_LOW_thresh",
			&data->uProxLoThresh_detect))
		data->uProxLoThresh_detect = DEFAULT_DETECT_LOW_THRESHOLD;

	pr_info("[SSP] detect-hi[%u] detect-low[%u]\n",
		data->uProxHiThresh_detect, data->uProxLoThresh_detect);
#endif
#else /* CONFIG_SENSORS_SSP_PROX_FACTORYCAL */
	if (of_property_read_u32(np, "ssp,prox-hi_thresh",
			&data->uProxHiThresh_default))
		data->uProxHiThresh_default = DEFAULT_HIGH_THRESHOLD;

	if (of_property_read_u32(np, "ssp,prox-low_thresh",
			&data->uProxLoThresh_default))
		data->uProxLoThresh_default = DEFAULT_LOW_THRESHOLD;

	pr_info("[SSP] hi-thresh[%u] low-thresh[%u]\n",
		data->uProxHiThresh_default, data->uProxLoThresh_default);

	if (of_property_read_u32(np, "ssp,prox-cal_hi_thresh",
			&data->uProxHiThresh_cal))
		data->uProxHiThresh_cal = DEFAULT_CAL_HIGH_THRESHOLD;

	if (of_property_read_u32(np, "ssp,prox-cal_LOW_thresh",
			&data->uProxLoThresh_cal))
		data->uProxLoThresh_cal = DEFAULT_CAL_LOW_THRESHOLD;

	pr_info("[SSP] cal-hi[%u] cal-low[%u]\n",
		data->uProxHiThresh_cal, data->uProxLoThresh_cal);
#endif

	data->uProxAlertHiThresh = DEFAULT_PROX_ALERT_HIGH_THRESHOLD;

#ifdef CONFIG_SENSORS_MULTIPLE_GLASS_TYPE
	if (of_property_read_u32(np, "ssp-glass-type", &data->glass_type))
		data->glass_type = 0;
#endif

	/* magnetic matrix */
	if (data->mag_type == 1) {
		if (of_property_read_u8_array(np, "ssp-mag-array",
		data->pdc_matrix, sizeof(data->pdc_matrix)))
			pr_err("no mag-array, set as 0");
	} else {
		if (!of_get_property(np, "ssp-mag-array", &len)) {
			pr_info("[SSP] No static matrix at DT for YAS532!(%pK)\n",
					data->static_matrix);
			goto dt_exit;
		}
		if (len/4 != 9) {
			pr_err("[SSP] Length/4:%d should be 9 for YAS532!\n", len/4);
			goto dt_exit;
		}
		data->static_matrix = kzalloc(9*sizeof(s16), GFP_KERNEL);
		pr_info("[SSP] static matrix Length:%d, Len/4=%d\n", len, len/4);

		for (i = 0; i < 9; i++) {
			if (of_property_read_u32_index(np, "ssp-mag-array", i, &temp)) {
				pr_err("[SSP] %s cannot get u32 of array[%d]!\n",
					__func__, i);
				goto dt_exit;
			}
			*(data->static_matrix+i) = (int)temp;
		}
	}
	if (of_property_read_u16_array(np, "ssp-thermi-up",
		data->tempTable_up, ARRAY_SIZE(data->tempTable_up)))
		pr_err("no thermi up table, set as 0");

	if (of_property_read_u16_array(np, "ssp-thermi-sub",
		data->tempTable_sub, ARRAY_SIZE(data->tempTable_sub)))
		pr_err("no thermi sub table, set as 0");

	/* Hall IC threshold */
	if (of_property_read_u16_array(np, "ssp-hall-threshold",
		data->hall_threshold, ARRAY_SIZE(data->hall_threshold))) {
		pr_err("[SSP]: %s - no hall-threshold, set as 0\n", __func__);
	} else {
		pr_info("[SSP]: %s - hall thr: %d %d %d %d %d\n", __func__,
		data->hall_threshold[0], data->hall_threshold[1],
		data->hall_threshold[2], data->hall_threshold[3],
		data->hall_threshold[4]);
	}

	return errorno;

dt_exit:
	if (data->static_matrix != NULL)
		kfree(data->static_matrix);
	return errorno;
}

#if defined(CONFIG_MUIC_NOTIFIER)
static int exynos_cpuidle_muic_notifier(struct notifier_block *nb,
				unsigned long action, void *data)
{
	struct ssp_data *ssp_data;
	muic_attached_dev_t attached_dev = *(muic_attached_dev_t *)data;

	ssp_data = container_of(nb, struct ssp_data, cpuidle_muic_nb);

	switch (attached_dev) {
	case ATTACHED_DEV_JIG_UART_OFF_MUIC:
	case ATTACHED_DEV_JIG_UART_OFF_VB_MUIC:
	case ATTACHED_DEV_JIG_UART_OFF_VB_OTG_MUIC:
	case ATTACHED_DEV_JIG_UART_OFF_VB_FG_MUIC:
	case ATTACHED_DEV_JIG_UART_ON_MUIC:
		if (action == MUIC_NOTIFY_CMD_DETACH)
			ssp_data->jig_is_attached = false;
		else if (action == MUIC_NOTIFY_CMD_ATTACH)
			ssp_data->jig_is_attached = true;
		else
			pr_err("[SSP] %s: ACTION Error!\n", __func__);
		break;
	default:
		break;
	}

	pr_info("[SSP] %s: dev=%d, action=%lu\n",
			__func__, attached_dev, action);

	return NOTIFY_DONE;
}
#endif

/*
 *#if defined (CONFIG_SENSORS_SSP_VLTE)
 *static int ssp_hall_ic_notify(struct notifier_block *nb,
 *                                unsigned long action, void *v)
 *{
 *        pr_info("[SSP] %s is called : fold state %lu\n", __func__, action);
 *        ssp_ckeck_lcd((int) action);
 *        return 0;
 *}
 *#endif
 */

/* S3: the motor callback (4.9 here) is ssp_motorcallback.c */


void ssp_timestamp_sync_work_func(struct work_struct *work)
{
	struct ssp_data *data = container_of((struct delayed_work *)work,
					struct ssp_data, work_ssp_tiemstamp_sync);
	struct ssp_msg *msg = kzalloc(sizeof(*msg), GFP_KERNEL);

	msg->cmd = MSG2AP_INST_TIMESTAMP_OFFSET;
	msg->gen_tagged = 1;	/* crownlte S2 (Sol R7 audit) */
	msg->gen = READ_ONCE(data->ts_sync_gen);
	msg->length = sizeof(data->timestamp_offset);
	msg->options = AP2HUB_WRITE;
	msg->buffer = kzalloc(sizeof(data->timestamp_offset), GFP_KERNEL);

	pr_info("handle_timestamp_sync: %lld\n", data->timestamp_offset);
	memcpy(msg->buffer, &(data->timestamp_offset), sizeof(data->timestamp_offset));

	ssp_spi_sync(data, msg, 1000);
	//pr_info("[SSP] %s : Motor state %d, iRet %d\n",__func__, data->motor_state, iRet);
}

void ssp_reset_work_func(struct work_struct *work)
{
	struct ssp_data *data = container_of((struct delayed_work *)work,
					struct ssp_data, work_ssp_reset);
	u64 current_timestamp = get_current_timestamp();

	pr_err("[SSP]: resumetimestamp %lld, current_timestamp %lld\n", data->resumeTimestamp, current_timestamp);
	/*
	 * crownlte S2 (Sol R5 #3, R6 #1): never reset the hub of a later
	 * session. Early exit here; the binding check is the one under
	 * comm_mutex in reset_mcu_gen(), atomic with the side effects.
	 */
	unsigned int gen = READ_ONCE(data->reset_gen);

	if (gen != READ_ONCE(data->shub_gen)) {
		pr_info("[SSP]: reset request of an ended hub session dropped\n");
		return;
	}
	if (data->resetting == false && current_timestamp - data->resumeTimestamp < 3000000000ULL) {
		mutex_lock(&data->ssp_enable_mutex);
		pr_err("[SSP]: reset scenario, flip cover issue.\n");
		reset_mcu_gen(data, gen);
		mutex_unlock(&data->ssp_enable_mutex);
	}
}

/*
 * crownlte S2: 4.9 bbd_init() called this through pssp_driver->probe() with
 * the BCM4773 spi_device and then moved the drvdata to a fake "dummy"
 * spi_device. On 6.12 bbd_init() calls ssp_bbd_probe() directly; the
 * spi_device drvdata stays the BBD transport's, the SSP data is returned.
 */
static int ssp_probe(struct spi_device *spi, struct ssp_data **out)
{
	struct ssp_data *data;
	int iRet = 0;

	pr_info("[SSP] %s, is called\n", __func__);

	data = kzalloc(sizeof(*data), GFP_KERNEL);

	if (data == NULL) {
		iRet = -ENOMEM;
		pr_err("[SSP] %s, failed to allocate memory for data\n",
			__func__);
		goto exit;
	}

	if (!spi->dev.of_node) {
		iRet = -ENODEV;
		goto err_setup;
	}
	iRet = ssp_parse_dt(&spi->dev, data);
	if (iRet) {
		pr_err("[SSP]: %s - Failed to parse DT\n", __func__);
		goto err_setup;
	}

	spi->mode = SPI_MODE_3;
	if (spi_setup(spi)) {
		pr_err("[SSP] %s, failed to setup spi\n", __func__);
		iRet = -ENODEV;
		goto err_setup;
	}

	data->bProbeIsDone = false;
	data->spi = spi;

#ifdef CONFIG_SENSORS_SSP_SHTC1
	mutex_init(&data->cp_temp_adc_lock);
	mutex_init(&data->bulk_temp_read_lock);
#endif

	mutex_init(&data->comm_mutex);
	mutex_init(&data->pending_mutex);
	mutex_init(&data->enable_mutex);
	mutex_init(&data->ssp_enable_mutex);
	mutex_init(&data->ssp_state_lock);	/* S3 */
	spin_lock_init(&data->ts_lock);		/* S3 */

	pr_info("\n#####################################################\n");

	initialize_variable(data);
	wake_lock_init(&data->ssp_wake_lock,
		WAKE_LOCK_SUSPEND, "ssp_wake_lock");

	wake_lock_init(&data->ssp_batch_wake_lock,
		WAKE_LOCK_SUSPEND, "ssp_batch_wake_lock");

	wake_lock_init(&data->ssp_comm_wake_lock,
		WAKE_LOCK_SUSPEND, "ssp_comm_wake_lock");

	iRet = initialize_input_dev(data);
	if (iRet < 0) {
		pr_err("[SSP]: %s - could not create input device\n", __func__);
		goto err_input_register_device;
	}

	iRet = initialize_debug_timer(data);
	if (iRet < 0) {
		pr_err("[SSP]: %s - could not create workqueue\n", __func__);
		goto err_create_workqueue;
	}

	iRet = initialize_sysfs(data);
	if (iRet < 0) {
		pr_err("[SSP]: %s - could not create sysfs\n", __func__);
		goto err_sysfs_create;
	}

	iRet = initialize_event_symlink(data);
	if (iRet < 0) {
		pr_err("[SSP]: %s - could not create symlink\n", __func__);
		goto err_symlink_create;
	}

#ifdef CONFIG_SENSORS_SSP_SENSORHUB
	/* init sensorhub device */
	iRet = ssp_sensorhub_initialize(data);
	if (iRet < 0) {
		/*
		 * S3: initialize cleans up after itself (4.9 then called
		 * remove again: a double free); the probe fails cleanly and
		 * bbd_init() stays retryable
		 */
		pr_err("%s: ssp_sensorhub_initialize err(%d)\n",
			__func__, iRet);
		data->hub_data = NULL;
		goto err_sensorhub;
	}
#endif
#ifdef CONFIG_SENSORS_SSP_HIFI_BATCHING
	/* HIFI Sensor + Batch Support */
	mutex_init(&data->batch_events_lock);

	data->batch_wq = create_singlethread_workqueue("ssp_batch_wq");
	if (!data->batch_wq) {
		iRet = -1;
		pr_err("[SSP]: %s - could not create batch workqueue\n",
			__func__);
		goto err_create_batch_workqueue;
	}

	/*
	 * S3: SHUB_INT (gpa4-0), falling edge, as 4.9 (ssp_dev.c:793-805).
	 * Off until SSP is enabled (IRQF_NO_AUTOEN instead of 4.9's request
	 * + disable_irq()); ssp_enable() switches it. Not a wake source (4.9
	 * neither). Without the gpio or the IRQ the VDIS gyro timestamps use
	 * the hub time, as on 4.9 when the request failed.
	 */
	data->irq_shub_int = -1;
	data->shub_int_on = false;
	data->ts_stacked_cnt = 0;
	if (data->shub_int) {
		int irq = gpiod_to_irq(data->shub_int);

		iRet = irq < 0 ? irq :
			request_irq(irq, ssp_shub_int_handler,
				    IRQF_TRIGGER_FALLING | IRQF_NO_AUTOEN,
				    "ssp-shub-int", data);
		if (iRet)
			pr_info("[SSP_IRQ]: SHUB_INT request_irq(%d) failed (%d): no HIFI/VDIS timestamp IRQ\n",
				irq, iRet);
		else
			data->irq_shub_int = irq;
		iRet = 0;
	}
	pr_info("[SSP_IRQ]: SHUB_INT %s (irq %d)\n", data->irq_shub_int >= 0 ?
		"requested, falling edge, enabled with SSP" :
		"not used (no ssp-shub-int gpio or irq)", data->irq_shub_int);
#endif
#ifdef CONFIG_SSP_MOTOR_CALLBACK
	/*
	 * S3: the haptic motor state to the hub (4.9 ssp_dev.c:835-850),
	 * created before anything can call it; registered at the end
	 */
	data->ssp_motor_wq = create_singlethread_workqueue("ssp_motor_wq");
	if (!data->ssp_motor_wq) {
		iRet = -ENOMEM;
		pr_err("[SSP]: %s - could not create motor workqueue\n",
			__func__);
		goto err_create_motor_workqueue;
	}
	INIT_WORK(&data->work_ssp_motor, ssp_motor_work_func);
#endif
	bbd_register(data, &ssp_bbd_callbacks);

#ifdef CONFIG_HAS_EARLYSUSPEND
	data->early_suspend.suspend = ssp_early_suspend;
	data->early_suspend.resume = ssp_late_resume;
	register_early_suspend(&data->early_suspend);
#endif

#if defined(CONFIG_MUIC_NOTIFIER)
	muic_notifier_register(&data->cpuidle_muic_nb,
		exynos_cpuidle_muic_notifier, MUIC_NOTIFY_DEV_CPUIDLE);
#endif

/*
 *#if defined (CONFIG_SENSORS_SSP_VLTE)
 *        data->hall_ic_nb.notifier_call = ssp_hall_ic_notify;
 *        hall_ic_register_notify(&data->hall_ic_nb);
 *#endif
 */


	pr_info("[SSP]: %s - probe success!\n", __func__);

	enable_debug_timer(data);
	data->bProbeIsDone = true;
	iRet = 0;

	INIT_DELAYED_WORK(&data->work_ssp_tiemstamp_sync, ssp_timestamp_sync_work_func);
	INIT_DELAYED_WORK(&data->work_ssp_reset, ssp_reset_work_func);

#ifdef CONFIG_SSP_MOTOR_CALLBACK
	ssp_motor_register(data);	/* S3: haptics may call from now on */
#endif

	*out = data;
	goto exit;

#ifdef CONFIG_SSP_MOTOR_CALLBACK
err_create_motor_workqueue:
#endif
#ifdef CONFIG_SENSORS_SSP_HIFI_BATCHING
	if (data->irq_shub_int >= 0)
		free_irq(data->irq_shub_int, data);	/* S3: never enabled */
	destroy_workqueue(data->batch_wq);
/* Test PIN for Camera - Gyro Sync */
err_create_batch_workqueue:
	mutex_destroy(&data->batch_events_lock);
#endif
#ifdef CONFIG_SENSORS_SSP_SENSORHUB
	ssp_sensorhub_remove(data);
err_sensorhub:
#endif
	remove_event_symlink(data);
err_symlink_create:
	remove_sysfs(data);
err_sysfs_create:
	destroy_workqueue(data->debug_wq);
err_create_workqueue:
	remove_input_dev(data);
err_input_register_device:
	wake_lock_destroy(&data->ssp_batch_wake_lock);
	wake_lock_destroy(&data->ssp_comm_wake_lock);
	wake_lock_destroy(&data->ssp_wake_lock);
	mutex_destroy(&data->comm_mutex);
	mutex_destroy(&data->pending_mutex);
	mutex_destroy(&data->enable_mutex);
	mutex_destroy(&data->ssp_enable_mutex);
#ifdef CONFIG_SENSORS_SSP_SHTC1
	mutex_destroy(&data->bulk_temp_read_lock);
	mutex_destroy(&data->cp_temp_adc_lock);
#endif

err_setup:
	kfree(data);
	pr_err("[SSP] %s, probe failed!\n", __func__);
exit:
	pr_info("#####################################################\n\n");
	return iRet;
}

void *ssp_bbd_probe(struct spi_device *spi)
{
	struct ssp_data *data = NULL;
	int ret;

	/* crownlte S2 glue first: lhd needs mcu_power, the HAL needs the cal */
	ret = crownlte_shub_s2_power_init(&spi->dev);
	if (ret)
		pr_err("[SSP] %s: power glue %d: mcu_power refuses writes\n",
		       __func__, ret);
	crownlte_shub_s2_cal_init(&spi->dev);

	ret = ssp_probe(spi, &data);
	if (ret || !data) {
		pr_err("[SSP] %s: probe failed %d\n", __func__, ret);
		return NULL;
	}
	crownlte_shub_s2_schedule_report(&spi->dev, data);
	return data;
}

/* the BBD PM notifier calls these (4.9: through the dummy spi_device) */
void ssp_bbd_suspend(void *ssp_data)
{
	struct ssp_data *data = ssp_data;

	func_dbg();

	if (data->ap_sleep) {
		gpiod_set_value(data->ap_sleep, 0);
		pr_err("[SSP]: status of suspend notifier: %d", gpiod_get_value(data->ap_sleep));
		gpiod_set_value(data->ap_sleep, 1);
	}
	data->uLastResumeState = MSG2SSP_AP_STATUS_SUSPEND;
	disable_debug_timer(data);

	data->bTimeSyncing = false;
	data->IsAPsuspend = true;
}

void ssp_bbd_resume(void *ssp_data)
{
	struct ssp_data *data = ssp_data;

	func_dbg();
	enable_debug_timer(data);
#ifdef CONFIG_SENSORS_SSP_HIFI_BATCHING
	data->resumeTimestamp = get_current_timestamp();
	data->bIsResumed = true;
#endif
	if (data->ap_sleep) {
		gpiod_set_value(data->ap_sleep, 1);
		pr_err("[SSP]: status of resume notifier: %d", gpiod_get_value(data->ap_sleep));
	}

	if (ssp_send_cmd(data, MSG2SSP_AP_STATUS_RESUME, 0) != SUCCESS)
		pr_err("[SSP]: %s MSG2SSP_AP_STATUS_RESUME failed\n",
			__func__);
	data->uLastResumeState = MSG2SSP_AP_STATUS_RESUME;
	data->IsAPsuspend = false;
}
