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
#include <linux/fs.h>
#include <linux/iio/iio.h>
#include <linux/iio/buffer.h>
#include <linux/iio/buffer_impl.h>

#define SSP_DEBUG_TIMER_SEC		(5 * HZ)

#define LIMIT_RESET_CNT			40
#define LIMIT_TIMEOUT_CNT		3


void ssp_dump_task(struct work_struct *work)
{
	struct ssp_big *big = container_of(work, struct ssp_big, work);

	/* crownlte S2: no MCU dump to /data/log (no kernel file I/O) */
	pr_err("[SSPBBD]: %s: MCU dump not stored (S2)\n", __func__);
	kfree(big);
}

void ssp_temp_task(struct work_struct *work)
{
#ifdef CONFIG_SENSORS_SSP_BBD
	pr_err("[SSPBBD]:TODO:%s()\n", __func__);
#else
	struct ssp_big *big;
	struct ssp_msg *msg;
	char *buffer;
	int buf_len, packet_len, residue;
	int iRet = 0, index = 0, i = 0, buffindex = 0;

	big = container_of(work, struct ssp_big, work);
	buf_len = big->length > DATA_PACKET_SIZE ?
		DATA_PACKET_SIZE : big->length;
	buffer = kzalloc(buf_len, GFP_KERNEL);
	residue = big->length;
#ifdef CONFIG_SENSORS_SSP_SHTC1
	mutex_lock(&big->data->bulk_temp_read_lock);
	if (big->data->bulk_buffer == NULL)
		big->data->bulk_buffer = kzalloc(sizeof(struct shtc1_buffer),
				GFP_KERNEL);
	big->data->bulk_buffer->len = big->length / 12;
#endif
	while (residue > 0) {
		packet_len = (residue > DATA_PACKET_SIZE) ?
				DATA_PACKET_SIZE : residue;

		msg = kzalloc(sizeof(*msg), GFP_KERNEL);
		msg->cmd = MSG2SSP_AP_GET_BIG_DATA;
		msg->length = packet_len;
		msg->options = AP2HUB_READ | (index++ << SSP_INDEX);
		msg->data = big->addr;
		msg->buffer = buffer;
		msg->free_buffer = 0;

		iRet = ssp_spi_sync(big->data, msg, 1000);
		if (iRet != SUCCESS) {
			pr_err("[SSP]: %s - Fail to receive data %d\n",
				__func__, iRet);
			break;
		}
		/* 12 = 1 chunk size for ks79.shin
		 * order is thermistor Bat, thermistor PA, Temp,
		 * Humidity, Baro, Gyro
		 * each data consist of 2bytes
		 */
		i = 0;
		while (packet_len - i >= 12) {
			ssp_dbg("[SSP]: %s %d %d %d %d %d %d", __func__,
					*((s16 *) (buffer + i + 0)), *((s16 *) (buffer + i + 2)),
					*((s16 *) (buffer + i + 4)), *((s16 *) (buffer + i + 6)),
					*((s16 *) (buffer + i + 8)), *((s16 *) (buffer + i + 10)));
#ifdef CONFIG_SENSORS_SSP_SHTC1
			big->data->bulk_buffer->batt[buffindex] = *((u16 *) (buffer + i + 0));
			big->data->bulk_buffer->chg[buffindex] = *((u16 *) (buffer + i + 2));
			big->data->bulk_buffer->temp[buffindex] = *((s16 *) (buffer + i + 4));
			big->data->bulk_buffer->humidity[buffindex] = *((u16 *) (buffer + i + 6));
			big->data->bulk_buffer->baro[buffindex] = *((s16 *) (buffer + i + 8));
			big->data->bulk_buffer->gyro[buffindex] = *((s16 *) (buffer + i + 10));
			buffindex++;
			i += 12;
#else
			buffindex++;
			i += 12;/* 6 ?? */
#endif
		}

		residue -= packet_len;
	}
#ifdef CONFIG_SENSORS_SSP_SHTC1
	if (iRet == SUCCESS)
		report_bulk_comp_data(big->data);
	mutex_unlock(&big->data->bulk_temp_read_lock);
#endif
	kfree(buffer);
	kfree(big);
	ssp_dbg("[SSP]: %s done\n", __func__);
#endif
}

/*************************************************************************/
/* SSP Debug timer function                                              */
/*************************************************************************/
int print_mcu_debug(char *pchRcvDataFrame, int *pDataIdx,
		int iRcvDataFrameLength)
{
	int iLength = 0;
#if SSP_DBG
	int cur = *pDataIdx;
#endif
	memcpy(&iLength, pchRcvDataFrame + *pDataIdx, sizeof(u16));
	*pDataIdx += sizeof(u16);

	if (iLength > iRcvDataFrameLength - *pDataIdx || iLength <= 0) {
		ssp_dbg("[SSP]: MSG From MCU - invalid debug length(%d/%d/%d)\n",
			iLength, iRcvDataFrameLength, cur);
		return iLength ? iLength : ERROR;
	}

	*pDataIdx += iLength;
	return 0;
}

/*
 * crownlte S2 (Sol R6 #1): a hub reset belongs to the hub session generation
 * gen it was decided in. The generation check and every side effect (SSP
 * off, pending list, bbd_mcu_reset(): LHD kill or RESET_REQ) run under
 * comm_mutex, the lock ssp_bbd_session_retired() takes to bump the
 * generation. So a reset either completes before a retirement or end
 * starts its cleanup (it hits the old lhd), or it sees the new generation
 * and does nothing; it can never reach the replacement lhd. Lock order:
 * ssp_enable_mutex -> comm_mutex -> pending_mutex / bbd node lock /
 * bbd.lk.lock; nothing here takes the hub session mutex.
 */
bool reset_mcu_gen(struct ssp_data *data, unsigned int gen)
{
	func_dbg();

	mutex_lock(&data->comm_mutex);
	if (data->torn_down) {	/* R17: the hub stack was removed */
		mutex_unlock(&data->comm_mutex);
		pr_info("[SSP]: reset request after the hub stack was removed dropped\n");
		return false;
	}
	if (gen != data->shub_gen) {
		mutex_unlock(&data->comm_mutex);
		pr_info("[SSP]: reset request of an ended hub session dropped (generation %u, now %u)\n",
			gen, data->shub_gen);
		return false;
	}
	ssp_enable(data, false);
	clean_pending_list(data);
	bbd_mcu_reset(false);

	data->uTimeOutCnt = 0;
	data->uComFailCnt = 0;
	data->mcuAbnormal = false;
	mutex_unlock(&data->comm_mutex);
	return true;
}

/* a reset decided now, for the current hub session */
void reset_mcu(struct ssp_data *data)
{
	reset_mcu_gen(data, READ_ONCE(data->shub_gen));
}

void sync_sensor_state(struct ssp_data *data)
{
	unsigned char uBuf[9] = {0,};
	unsigned int uSensorCnt;
	int iRet = 0;

	gyro_open_calibration(data);
	iRet = set_gyro_cal(data);
	if (iRet < 0)
		pr_err("[SSP]: %s - set_gyro_cal failed\n", __func__);

	iRet = set_accel_cal(data);
	if (iRet < 0)
		pr_err("[SSP]: %s - set_accel_cal failed\n", __func__);

#ifdef CONFIG_SENSORS_SSP_SX9306
	if (atomic64_read(&data->aSensorEnable) & (1 << GRIP_SENSOR)) {
		open_grip_caldata(data);
		set_grip_calibration(data, true);
	}
#endif

	udelay(10);

	for (uSensorCnt = 0; uSensorCnt < SENSOR_MAX; uSensorCnt++) {
		mutex_lock(&data->enable_mutex);
		if (atomic64_read(&data->aSensorEnable) & (1ULL << uSensorCnt)) {
			s32 dMsDelay =
				get_msdelay(data->adDelayBuf[uSensorCnt]);
			memcpy(&uBuf[0], &dMsDelay, 4);
			memcpy(&uBuf[4], &data->batchLatencyBuf[uSensorCnt], 4);
			uBuf[8] = data->batchOptBuf[uSensorCnt];
			send_instruction(data, ADD_SENSOR, uSensorCnt, uBuf, 9);
			udelay(10);
		}
		mutex_unlock(&data->enable_mutex);
	}
        if (atomic64_read(&data->aSensorEnable) & (1ULL << GYROSCOPE_SENSOR))
                send_vdis_flag(data, data->IsVDIS_Enabled);

	if (data->bProximityRawEnabled == true) {
		s32 dMsDelay = 20;

		memcpy(&uBuf[0], &dMsDelay, 4);
		send_instruction(data, ADD_SENSOR, PROXIMITY_RAW, uBuf, 4);
	}

	set_proximity_threshold(data);
	set_light_coef(data);

	data->bMcuDumpMode = ssp_check_sec_dump_mode();
	iRet = ssp_send_cmd(data, MSG2SSP_AP_MCU_SET_DUMPMODE,
		data->bMcuDumpMode);
	if (iRet < 0)
		pr_err("[SSP]: %s - MSG2SSP_AP_MCU_SET_DUMPMODE failed\n",
			__func__);
}

static void print_sensordata(struct ssp_data *data, unsigned int uSensor)
{
	switch (uSensor) {
	case ACCELEROMETER_SENSOR:
		ssp_dbg("[SSP] %u : %d, %d, %d (%ums, %dms)\n", uSensor,
			data->buf[uSensor].x, data->buf[uSensor].y,
			data->buf[uSensor].z,
			get_msdelay(data->adDelayBuf[uSensor]),
			data->batchLatencyBuf[uSensor]);
		break;
	case GYROSCOPE_SENSOR:
#ifdef CONFIG_SENSORS_SSP_INTERRUPT_GYRO_SENSOR
	case INTERRUPT_GYRO_SENSOR:
#endif
		ssp_dbg("[SSP] %u : %d, %d, %d (%ums, %dms)\n", uSensor,
			data->buf[uSensor].gyro.x, data->buf[uSensor].gyro.y,
			data->buf[uSensor].gyro.z,
			get_msdelay(data->adDelayBuf[uSensor]),
			data->batchLatencyBuf[uSensor]);
		break;
	case GEOMAGNETIC_SENSOR:
		ssp_dbg("[SSP] %u : %d, %d, %d, %d (%ums)\n", uSensor,
			data->buf[uSensor].cal_x, data->buf[uSensor].cal_y,
			data->buf[uSensor].cal_z, data->buf[uSensor].accuracy,
			get_msdelay(data->adDelayBuf[uSensor]));
		break;
	case GEOMAGNETIC_UNCALIB_SENSOR:
		ssp_dbg("[SSP] %u : %d, %d, %d, %d, %d, %d (%ums)\n",
			uSensor,
			data->buf[uSensor].uncal_x,
			data->buf[uSensor].uncal_y,
			data->buf[uSensor].uncal_z,
			data->buf[uSensor].offset_x,
			data->buf[uSensor].offset_y,
			data->buf[uSensor].offset_z,
			get_msdelay(data->adDelayBuf[uSensor]));
		break;
	case PRESSURE_SENSOR:
		ssp_dbg("[SSP] %u : %d, %d (%ums, %dms)\n", uSensor,
			data->buf[uSensor].pressure,
			data->buf[uSensor].temperature,
			get_msdelay(data->adDelayBuf[uSensor]),
			data->batchLatencyBuf[uSensor]);
		break;
	case GESTURE_SENSOR:
		ssp_dbg("[SSP] %u : %d, %d, %d, %d (%ums)\n", uSensor,
			data->buf[uSensor].data[3], data->buf[uSensor].data[4],
			data->buf[uSensor].data[5], data->buf[uSensor].data[6],
			get_msdelay(data->adDelayBuf[uSensor]));
		break;
	case TEMPERATURE_HUMIDITY_SENSOR:
		ssp_dbg("[SSP] %u : %d, %d, %d (%ums)\n", uSensor,
			data->buf[uSensor].x, data->buf[uSensor].y,
			data->buf[uSensor].z,
			get_msdelay(data->adDelayBuf[uSensor]));
		break;
	case LIGHT_SENSOR:
		ssp_dbg("[SSP] %u : %u, %u, %u, %u, %u, %u (%ums)\n", uSensor,
			data->buf[uSensor].r, data->buf[uSensor].g,
			data->buf[uSensor].b, data->buf[uSensor].w,
			data->buf[uSensor].a_time, data->buf[uSensor].a_gain,
			get_msdelay(data->adDelayBuf[uSensor]));
		break;
	case LIGHT_FLICKER_SENSOR:
		ssp_dbg("[SSP] %u : %u, (%ums)\n", uSensor,
			data->buf[uSensor].light_flicker, get_msdelay(data->adDelayBuf[uSensor]));
		break;
	case LIGHT_CCT_SENSOR:
		ssp_dbg("[SSP] %u : %u, %u, %u, %u, %u, %u (%ums)\n", uSensor,
			data->buf[uSensor].r, data->buf[uSensor].g,
			data->buf[uSensor].b, data->buf[uSensor].w,
			data->buf[uSensor].a_time, data->buf[uSensor].a_gain,
			get_msdelay(data->adDelayBuf[uSensor]));
		break;
	case PROXIMITY_SENSOR:
		ssp_dbg("[SSP] %u : %d, %d (%ums)\n", uSensor,
			data->buf[uSensor].prox_detect, data->buf[uSensor].prox_adc,
			get_msdelay(data->adDelayBuf[uSensor]));
		break;
	case PROXIMITY_POCKET:
		ssp_dbg("[SSP] %u : %d, %d (%ums)\n", uSensor,
			data->buf[uSensor].proximity_pocket_detect, data->buf[uSensor].proximity_pocket_adc,
			get_msdelay(data->adDelayBuf[uSensor]));
		break;
	case PROXIMITY_ALERT_SENSOR:
		ssp_dbg("[SSP] %u : %d, %d (%ums)\n", uSensor,
			data->buf[uSensor].prox_alert_detect, data->buf[uSensor].prox_alert_adc,
			get_msdelay(data->adDelayBuf[uSensor]));
		break;
	case STEP_DETECTOR:
		ssp_dbg("[SSP] %u : %u (%ums, %dms)\n", uSensor,
			data->buf[uSensor].step_det,
			get_msdelay(data->adDelayBuf[uSensor]),
			data->batchLatencyBuf[uSensor]);
		break;
	case GAME_ROTATION_VECTOR:
	case ROTATION_VECTOR:
		ssp_dbg("[SSP] %u : %d, %d, %d, %d, %d (%ums, %dms)\n", uSensor,
			data->buf[uSensor].quat_a, data->buf[uSensor].quat_b,
			data->buf[uSensor].quat_c, data->buf[uSensor].quat_d,
			data->buf[uSensor].acc_rot,
			get_msdelay(data->adDelayBuf[uSensor]),
			data->batchLatencyBuf[uSensor]);
		break;
	case SIG_MOTION_SENSOR:
		ssp_dbg("[SSP] %u : %u(%ums)\n", uSensor,
			data->buf[uSensor].sig_motion,
			get_msdelay(data->adDelayBuf[uSensor]));
		break;
	case GYRO_UNCALIB_SENSOR:
		ssp_dbg("[SSP] %u : %d, %d, %d, %d, %d, %d (%ums)\n", uSensor,
			data->buf[uSensor].uncal_gyro.x, data->buf[uSensor].uncal_gyro.y,
			data->buf[uSensor].uncal_gyro.z, data->buf[uSensor].uncal_gyro.offset_x,
			data->buf[uSensor].uncal_gyro.offset_y,
			data->buf[uSensor].uncal_gyro.offset_z,
			get_msdelay(data->adDelayBuf[uSensor]));
		break;
	case STEP_COUNTER:
		ssp_dbg("[SSP] %u : %u(%ums)\n", uSensor,
			data->buf[uSensor].step_diff,
			get_msdelay(data->adDelayBuf[uSensor]));
		break;
	case LIGHT_IR_SENSOR:
		ssp_dbg("[SSP] %u : %u, %u, %u, %u, %u, %u, %u (%ums)\n", uSensor,
			data->buf[uSensor].irdata,
			data->buf[uSensor].ir_r, data->buf[uSensor].ir_g,
			data->buf[uSensor].ir_b, data->buf[uSensor].ir_w,
			data->buf[uSensor].ir_a_time, data->buf[uSensor].ir_a_gain,
			get_msdelay(data->adDelayBuf[uSensor]));
		break;
	case TILT_DETECTOR:
		ssp_dbg("[SSP] %u : %u(%ums)\n", uSensor,
			data->buf[uSensor].tilt_detector,
		get_msdelay(data->adDelayBuf[uSensor]));
		break;
	case PICKUP_GESTURE:
		ssp_dbg("[SSP] %u : %u(%ums)\n", uSensor,
			data->buf[uSensor].pickup_gesture,
			get_msdelay(data->adDelayBuf[uSensor]));
		break;
	case THERMISTOR_SENSOR:
		ssp_dbg("[SSP] %u : %u %u (%ums)\n", uSensor,
			data->buf[uSensor].thermistor_type,
			data->buf[uSensor].thermistor_raw,
			get_msdelay(data->adDelayBuf[uSensor]));
		break;
	case ACCEL_UNCALIB_SENSOR:
		ssp_dbg("[SSP] %u : %d, %d, %d, %d, %d, %d (%ums)\n", uSensor,
			data->buf[uSensor].uncal_x, data->buf[uSensor].uncal_y,
			data->buf[uSensor].uncal_z, data->buf[uSensor].offset_x,
			data->buf[uSensor].offset_y,
			data->buf[uSensor].offset_z,
			get_msdelay(data->adDelayBuf[uSensor]));
		break;
	case WAKE_UP_MOTION:
		ssp_dbg("[SSP] %u : %d (%ums)\n", uSensor,
			data->buf[uSensor].wakeup_motion,
			get_msdelay(data->adDelayBuf[uSensor]));
		fallthrough;
	case BULK_SENSOR:
	case GPS_SENSOR:
		break;
	default:
		ssp_dbg("[SSP] Wrong sensorCnt: %u\n", uSensor);
		break;
	}
}
/*
 *check_sensor_event
 *- return
 *        true : there is no accel or light sensor event over 5sec when sensor is registered
 */
static bool check_wait_event(struct ssp_data *data)
{
	u64 timestamp = get_current_timestamp();
	int check_sensors[2] = {ACCELEROMETER_SENSOR, LIGHT_SENSOR};
	int i, sensor;
	bool res = false;
	int arrSize = (ANDROID_VERSION < 90000 ? 2 : 1);

	for (i = 0 ; i < arrSize ; i++) { // because light sensor does not check anymore
		sensor = check_sensors[i];
		//the sensor is registered
		if ((atomic64_read(&data->aSensorEnable) & (1 << sensor) && !(data->IsGyroselftest))
			//non batching mode
			&& data->IsBypassMode[sensor] == 1
			//there is no sensor event over 3sec
			&& data->LastSensorTimeforReset[sensor] + 7000000000ULL < timestamp) {
			pr_info("[SSP] %s - sensor(%d) last = %lld, cur = %lld\n",
				__func__, sensor, data->LastSensorTimeforReset[sensor], timestamp);
			res = true;
			data->uNoRespSensorCnt++;
		}
		//pr_info("[SSP]test %s - sensor(%d mode %d) last = %lld, cur = %lld\n",
		//__func__,sensor,data->IsBypassMode[sensor],data->LastSensorTimeforReset[sensor],timestamp);
	}

	return res;
}

static void debug_work_func(struct work_struct *work)
{
	unsigned int uSensorCnt;
	struct ssp_data *data = container_of(work, struct ssp_data, work_debug);
	/* crownlte S2 (Sol R6 #1): the reset below is decided for this generation */
	unsigned int gen = READ_ONCE(data->shub_gen);

	ssp_dbg("[SSP]: %s(%u) - Sensor state: 0x%llx, RC: %u(%u, %u, %u), CC: %u, TC: %u NSC: %u EC: %u GPS: %s\n",
		__func__, data->uIrqCnt, data->uSensorState, data->uResetCnt, data->mcuCrashedCnt, data->IsNoRespCnt,
		data->resetCntGPSisOn, data->uComFailCnt, data->uTimeOutCnt, data->uNoRespSensorCnt, data->errorCount,
		data->IsGpsWorking ? "true" : "false");
    
	/* crownlte S2 (Sol R1 #1): bounded, printed once per LHD:STOP */
	mutex_lock(&ssp_reset_info_lock);
	if (data->resetInfoDebug[0]) {
		pr_info("[SSP]: %.*s(%lld, %lld)\n",
			(int)strnlen(data->resetInfoDebug, sizeof(data->resetInfoDebug)),
			data->resetInfoDebug, data->resetInfoDebugTime, get_current_timestamp());
		data->resetInfoDebug[0] = 0;
	}
	mutex_unlock(&ssp_reset_info_lock);

	for (uSensorCnt = 0; uSensorCnt < SENSOR_MAX; uSensorCnt++) {
		if ((atomic64_read(&data->aSensorEnable) & (1ULL << uSensorCnt))
			|| data->batchLatencyBuf[uSensorCnt]) {
			print_sensordata(data, uSensorCnt);
			if (data->indio_dev[uSensorCnt] != NULL
					&& list_empty(&data->indio_dev[uSensorCnt]->buffer->buffer_list)) {
				pr_err("[SSP] %u : buffer_list of iio:device%d is empty!\n",
						 uSensorCnt, iio_device_id(data->indio_dev[uSensorCnt]));
			}
		}
	}

	if (data->resetting)
		goto exit;

	if (((atomic64_read(&data->aSensorEnable) & (1 << ACCELEROMETER_SENSOR))
	&& (data->batchLatencyBuf[ACCELEROMETER_SENSOR] == 0)
		&& (data->uIrqCnt == 0) && (data->uTimeOutCnt > 0))
		|| (data->uTimeOutCnt > LIMIT_TIMEOUT_CNT)
		|| (check_wait_event(data))
		|| (data->mcuAbnormal == true)) {

		mutex_lock(&data->ssp_enable_mutex);
			pr_info("[SSP] : %s - uTimeOutCnt(%u), pending(%u)\n",
				__func__, data->uTimeOutCnt,
				!list_empty(&data->pending_list));
			reset_mcu_gen(data, gen);
		mutex_unlock(&data->ssp_enable_mutex);
	}

exit:
	data->uIrqCnt = 0;
}

static void debug_timer_func(struct timer_list *t)
{
	struct ssp_data *data = from_timer(data, t, debug_timer);

	/* R17 (Sol R16-S2): no work and no re-arm once the hub stack is gone */
	if (READ_ONCE(data->torn_down))
		return;
	queue_work(data->debug_wq, &data->work_debug);
	mod_timer(&data->debug_timer,
		round_jiffies_up(jiffies + SSP_DEBUG_TIMER_SEC));
}

void enable_debug_timer(struct ssp_data *data)
{
	/* R17 (Sol R16-S2): the enable_irq store, a PM resume: not after teardown */
	if (READ_ONCE(data->torn_down))
		return;
	mod_timer(&data->debug_timer,
		round_jiffies_up(jiffies + SSP_DEBUG_TIMER_SEC));
}

/*
 * R18 (Sol R17-S1): waits for debug_work_func(), which takes
 * ssp_enable_mutex (and, below it, comm_mutex and reset_mutex): never call
 * this or shutdown_debug_timer() with one of those held. Callers: the
 * enable_irq store (ssp_enable_irq_lock only), the PM notifier (none),
 * ssp_bbd_teardown() (the teardown gate only).
 */
void disable_debug_timer(struct ssp_data *data)
{
	del_timer_sync(&data->debug_timer);
	cancel_work_sync(&data->work_debug);
}

/*
 * R17 (Sol R16-S2): terminal (ssp_bbd_teardown(), after torn_down): the
 * timer is shut down, so an enable_debug_timer() that read torn_down just
 * before it was set cannot arm it again (mod_timer() is then a no-op).
 */
void shutdown_debug_timer(struct ssp_data *data)
{
	timer_shutdown_sync(&data->debug_timer);
	cancel_work_sync(&data->work_debug);
}

int initialize_debug_timer(struct ssp_data *data)
{
	timer_setup(&data->debug_timer, debug_timer_func, 0);

	data->debug_wq = create_singlethread_workqueue("ssp_debug_wq");
	if (!data->debug_wq)
		return ERROR;

	INIT_WORK(&data->work_debug, debug_work_func);
	return SUCCESS;
}

/* if returns true dump mode on */
unsigned int ssp_check_sec_dump_mode(void)
{
#if 0 /* def CONFIG_SEC_DEBUG */
	if (sec_debug_level.en.kernel_fault == 1)
		return 1;
	else
		return 0;
#endif
	return 0;
}
