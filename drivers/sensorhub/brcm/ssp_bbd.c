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


bool ssp_dbg;
bool ssp_pkt_dbg;

#define dprint(fmt, args...) \
	do { \
		if (unlikely(ssp_dbg)) \
			pr_debug("[SSPBBD]:(%s:%d): " fmt, \
			__func__, __LINE__, ##args); \
	} while (0)

#define DEBUG_SHOW_HEX_SEND(msg, len) \
	do { \
		if (unlikely(ssp_pkt_dbg)) { \
			print_hex_dump(KERN_INFO, "SSP->MCU: ", \
			DUMP_PREFIX_NONE, 16, 1, (msg), (len), true); \
		} \
	} while (0)

#define DEBUG_SHOW_HEX_RECV(msg, len) \
	do { \
		if (unlikely(ssp_pkt_dbg)) {\
			print_hex_dump(KERN_INFO, "SSP<-MCU: ", \
			DUMP_PREFIX_NONE, 16, 1, (msg), (len), true); \
		} \
	} while (0)

enum packet_state_e {
	WAITFOR_PKT_HEADER = 0,
	WAITFOR_PKT_COMPLETE
};

#define MAX_SSP_DATA_SIZE	(4*BBD_MAX_DATA_SIZE)
struct ssp_packet_state {
	u8 buf[MAX_SSP_DATA_SIZE];
	s32 rxlen;

	enum packet_state_e state;
	bool islocked;

	u8 type;
	u16 opts;
	u16 required;
	struct ssp_msg *msg;
	bool discard;	/* crownlte S2 (Sol R9-S2): skip `required` bytes, keep nothing */
};
struct ssp_packet_state ssp_pkt;
static unsigned int ssp_pkt_unmatched;	/* hub answers without a request (Sol R9-S2) */
static unsigned int ssp_pkt_badlen;	/* answers whose length differs from the request (X1) */
/*
 * crownlte S2 (Sol R8): serialises the assembler (RX worker) with its resets
 * (MCU ready, hub restart, session change). Lock order: xfer_lock ->
 * ssp_pkt_lock -> pending_mutex.
 */
static DEFINE_MUTEX(ssp_pkt_lock);

/*
 * ssp_pkt_lock held. Back to "waiting for a header"; a request whose answer
 * was half received (already off pending_list, so no cleanup pass sees it)
 * is aborted: its waiter is woken with a failure and it is freed.
 */
static void ssp_pkt_drop_locked(struct ssp_data *data, const char *why)
{
	if (ssp_pkt.msg) {
		mutex_lock(&data->pending_mutex);
		ssp_msg_abort_locked(ssp_pkt.msg);
		mutex_unlock(&data->pending_mutex);
		pr_info("[SSPBBD] partially received hub answer dropped (%s)\n", why);
	}
	ssp_pkt.msg = NULL;
	ssp_pkt.rxlen = 0;
	ssp_pkt.required = 4;
	ssp_pkt.state = WAITFOR_PKT_HEADER;
	ssp_pkt.type = 0;
	ssp_pkt.opts = 0;
	ssp_pkt.discard = false;
}

/* crownlte S2 (Sol R8 S3): the hub was powered on or starts a new patch */
void ssp_bbd_link_restarted(void *ssp_data)
{
	mutex_lock(&ssp_pkt_lock);
	ssp_pkt_drop_locked(ssp_data, "hub restarted");
	mutex_unlock(&ssp_pkt_lock);
}

/*
 * transfer ssp data to mcu thru bbd driver.
 *
 * @data:	ssp data pointer
 * @msg:	ssp message
 * @done:	completion
 * @timeout:	wait response time (ms)
 *
 * @return:	 1 = success, -1 = failed to send data to bbd
 *		-2 = failed to get response from mcu
 */
int bbd_do_transfer(struct ssp_data *data, struct ssp_msg *msg,
		struct completion *done, int timeout) {
	int status = 0;
	bool msg_dead = false, ssp_down = false, msg_aborted = false;
	bool use_no_irq = false;
	unsigned int gen;
	int ssp_packet_size = 0;
	int ssp_msg_type = 0;

	if (data == NULL || msg == NULL) {
		pr_err("%s():[SSPBBD] data or msg is NULL\n", __func__);
		return -1;
	}

	ssp_packet_size = msg->length;
	ssp_msg_type = msg->options  & SSP_SPI_MASK;

	mutex_lock(&data->comm_mutex);

	if (timeout)
		wake_lock(&data->ssp_comm_wake_lock);

	ssp_down = data->bSspShutdown;
	gen = data->shub_gen;	/* crownlte S2 (Sol R5 #3) */
	/* crownlte S2 (Sol R7 audit): a request queued by an ended session */
	if (!ssp_down && msg->gen_tagged && msg->gen != gen) {
		pr_info("[SSPBBD]: request of an ended hub session dropped (generation %u, now %u)\n",
			msg->gen, gen);
		ssp_down = true;
	}

	if (ssp_down) {
		pr_err("[SSPBBD]: ssp_down == true. returning\n");
		clean_msg(msg);
		mdelay(5);
		if (timeout)
			wake_unlock(&data->ssp_comm_wake_lock);

		mutex_unlock(&data->comm_mutex);
		return -1;
	}

	msg->dead_hook = &msg_dead;
	msg->abort_hook = &msg_aborted;	/* crownlte S2 (Sol R8) */
	msg->dead = false;
	msg->done = done;
	use_no_irq = (msg->length == 0);

	mutex_lock(&data->pending_mutex);

	if ((ssp_msg_type != AP2HUB_WRITE || ssp_packet_size <= MAX_SSP_PACKET_SIZE)
			&& bbd_send_packet((unsigned char *)msg, 9) > 0) {
		status = 1;
		DEBUG_SHOW_HEX_SEND(msg, 9);
	} else {
		pr_err("[SSP]: %s bbd_send_packet fail!!\n", __func__);
		if (ssp_packet_size <= MAX_SSP_PACKET_SIZE)
			data->uTimeOutCnt++;
		else
			pr_err("[SSPBBD]: packet size of ssp must be less than %d, but %d\n",
					MAX_SSP_PACKET_SIZE, (int)msg->length);
		clean_msg(msg);
		mutex_unlock(&data->pending_mutex);
		if (timeout)
			wake_unlock(&data->ssp_comm_wake_lock);

		mutex_unlock(&data->comm_mutex);
		return -1;
	}

	if (!use_no_irq) {
		/* moved UP */
		/* mutex_lock(&data->pending_mutex);*/
		list_add_tail(&msg->list, &data->pending_list);
		/* moved down */
		/* mutex_unlock(&data->pending_mutex);*/
	}

	mutex_unlock(&data->pending_mutex);

	if (status == 1 && done != NULL) {
		dprint("waiting completion ...\n");
		if (wait_for_completion_timeout(done,
				msecs_to_jiffies(timeout)) == 0) {

			pr_err("[SSPBBD] %s(): completion is timeout!\n",
				__func__);

			pr_err("[SSPBBD] %s(): state of mcu power(%d)\n", __func__,
					crownlte_shub_s2_mcu_power_get());

			bcm4773_debug_info();

			status = -2;
			/* crownlte S2 (Sol R8): see the ownership rules below */
		} else {
			dprint("completion is cleared !\n");
		}
	}

	/*
	 * crownlte S2 (Sol R8): who owns the request after this waiter.
	 * - answered or aborted (msg_dead): already freed;
	 * - timed out while still on pending_list (no answer started): this
	 *   waiter takes it off and frees it (4.9 dropped it and leaked it);
	 * - timed out while the packet assembler holds it (answer in flight):
	 *   the assembler frees it when the answer completes or is dropped; the
	 *   caller's buffer is detached first, so nothing is written into it
	 *   after this returns.
	 */
	mutex_lock(&data->pending_mutex);
	if (msg != NULL && !msg_dead) {
		bool own = status == -2 && !use_no_irq &&
			   msg->list.next != NULL && msg->list.next != LIST_POISON1;

		if (own)
			list_del(&msg->list);
		msg->done = NULL;
		msg->dead_hook = NULL;
		msg->abort_hook = NULL;

		if (status != 1)
			msg->dead = true;
		if (status != 1 && !own && !msg->free_buffer)
			msg->buffer = NULL;	/* the caller's; the answer is discarded */
		if (status == -2)
			data->uTimeOutCnt++;
		if (own)
			clean_msg(msg);
	}
	mutex_unlock(&data->pending_mutex);
	if (msg_aborted && status == 1)
		status = -1;	/* ended without its answer: not a success, not a timeout */

	if (use_no_irq)
		clean_msg(msg);

	if (timeout)
		wake_unlock(&data->ssp_comm_wake_lock);

	/*
	 * crownlte S2 (Sol R6 #1): queue the reset with its generation before
	 * comm_mutex is released, so a later generation bump is ordered after
	 * it and the work's checks see that bump
	 */
	if (status == -2) {
		WRITE_ONCE(data->reset_gen, gen);
		schedule_delayed_work(&data->work_ssp_reset, msecs_to_jiffies(100));
	}
	mutex_unlock(&data->comm_mutex);

	if (status == -2) {
		u64 current_timestamp = get_current_timestamp();

		pr_err("[SSPBBD] %s(): queue work to sensorhub reset(%lld, %lld)\n",
				__func__, data->resumeTimestamp, current_timestamp);
	}

	return status;
}

/****************************************************************
 *
 * Callback functios
 *
 ****************************************************************/

/*
 * callback function:
 *	called this function by bbdpl when packet comes from MCU
 *
 * @ssh_data:	ssh data pointer
 *
 * @return:	0 = success, -1 = failure
 *
 */
int callback_bbd_on_packet_alarm(void *ssh_data)
{
	struct ssp_data *data = (struct ssp_data *)ssh_data;

	if (ssh_data == NULL)
		return -1;
#if 0
	/* check if already processing work queue */
	if (mutex_is_locked(&data->pending_mutex)) {
		dprint("already processing work queue\n");
		return 0;
	}
#endif
	/*data->bbd_on_packet_wq could be destroyed while shutdown. */
	mutex_lock(&shutdown_lock);

	if (data->bbd_on_packet_wq &&
		queue_work(data->bbd_on_packet_wq,
			&data->work_bbd_on_packet)) {

		/* in case of adding the work to queue */
		mutex_unlock(&shutdown_lock);
		dprint("queue_work ok!!\n");
		return 0;
	}
	mutex_unlock(&shutdown_lock);

	return 0;
}

/*
 * callback function
 *	called this function by bbdpl whenever mcu is(not) ready
 *
 * @ssh_data:	ssh data pointer
 * @ready:	true = ready, false = not ready
 *
 * @return:	0 = success, -1 = failure
 */
/* X2: ESW:READY assembler reset; called with xfer_lock held */
static void ssp_bbd_ready_drop(void *ssp_data)
{
	mutex_lock(&ssp_pkt_lock);
	ssp_pkt_drop_locked(ssp_data, "hub ready");
	mutex_unlock(&ssp_pkt_lock);
}

int callback_bbd_on_mcu_ready(void *ssh_data, bool ready)
{
	struct ssp_data *data = (struct ssp_data *)ssh_data;

	if (data == NULL)
		return -1;

	if (ready == true) {
		/* Start queue work for initializing MCU */
		data->bFirstRef == true ? data->bFirstRef = false : data->uResetCnt++;
		if (data->IsGpsWorking)
			data->resetCntGPSisOn++;
		/*
		 * crownlte S2 (Sol R8 S1): a half-received answer is reclaimed,
		 * not lost. X2: inside an xfer_lock section, so no RX pass is cut
		 * by it (order xfer_lock -> ssp_pkt_lock -> pending_mutex). Runs
		 * in lhd's ESW:READY control write (bbd_control()), never in the
		 * RX worker, so xfer_lock is not held here.
		 */
		bcm_spi_rx_serialized(ssp_bbd_ready_drop, data);
		wake_lock_timeout(&data->ssp_wake_lock, HZ);
		/* crownlte S2 (Sol R5 #3): the work serves this session generation */
		WRITE_ONCE(data->mcu_ready_gen, READ_ONCE(data->shub_gen));
		queue_work(data->bbd_mcu_ready_wq, &data->work_bbd_mcu_ready);
	} else {
		/* Disable SSP */
		ssp_enable(data, false);
		dprint("MCU is not ready and disabled SSP\n");
	}

	return 0;
}

/*
 * callback function
 *	called this function by bbdpl when received control command from LHD
 *
 * @ssh_data:	ssh data pointer
 * @str_ctrl:	string type control command
 *
 * @return:	0 = success, -1 = failure
 */
DEFINE_MUTEX(ssp_reset_info_lock);

/*
 * crownlte S2 (Sol R1 #1): bounded. Copies src (at most srclen bytes, up to
 * the first ';', without '"', '<' and '>') into dst and always terminates it.
 */
static void makeResetInfoString(const char *src, size_t srclen, char *dst, size_t dstsize)
{
	size_t i, idx = 0;

	if (!dstsize)
		return;
	for (i = 0; i < srclen && src[i] && idx < dstsize - 1; i++) {
		if (src[i] == '"' || src[i] == '<' || src[i] == '>')
			continue;
		if (src[i] == ';')
			break;
		dst[idx++] = src[i];
	}
	dst[idx] = 0;
}
int callback_bbd_on_control(void *ssh_data, const char *str_ctrl)
{
	struct ssp_data *data = (struct ssp_data *)ssh_data;

	if (!ssh_data || !str_ctrl)
		return -1;

	if (strstr(str_ctrl, ESW_CTRL_CRASHED)) {
		data->IsMcuCrashed = true;
		data->mcuCrashedCnt++;
	} else if (strstr(str_ctrl, BBD_CTRL_GPS_OFF) || strstr(str_ctrl, BBD_CTRL_GPS_ON)) {
		data->IsGpsWorking = (strstr(str_ctrl, "CORE_OFF") ? 0 : 1);
	} else if (!strncmp(str_ctrl, BBD_CTRL_LHD_STOP, strlen(BBD_CTRL_LHD_STOP))) {
		/*
		 * crownlte S2 (Sol R1 #1): "LHD:STOP[ <info>]" at the start only;
		 * the info is truncated to resetInfo minus its terminator.
		 */
		const char *info = str_ctrl + strlen(BBD_CTRL_LHD_STOP);
		size_t n, full;

		if (*info == ' ')
			info++;
		full = strnlen(info, sizeof(data->resetInfo));
		n = min(full, sizeof(data->resetInfo) - 1);
		mutex_lock(&ssp_reset_info_lock);
		memset(data->resetInfo, 0, sizeof(data->resetInfo));
		memcpy(data->resetInfo, info, n);
		if (n) {
			/* this value is used on debug work func */
			makeResetInfoString(data->resetInfo, n, data->resetInfoDebug,
					    sizeof(data->resetInfoDebug));
			data->resetInfoDebugTime = get_current_timestamp();
		}
		mutex_unlock(&ssp_reset_info_lock);
		if (full > n)
			pr_warn("[SSPBBD] LHD:STOP info truncated to %zu bytes\n", n);
	}
	dprint("Received string command from LHD(=%s)\n", str_ctrl);

	return 0;
}
/*
 * callback function
 *	called this function by bbdpl when reset mcu from bbd
 *
 * @ssh_data:	ssh data pointer
 *
 * @return:	0 = success, -1 = failure
 */
int callback_bbd_on_mcu_reset(void *ssh_data, bool IsNoResp)
{
	struct ssp_data *data = (struct ssp_data *)ssh_data;

	if (!data)
		return -1;
        if(IsNoResp && !data->resetting)
            data->IsNoRespCnt++;

	data->resetting = true;
	//data->uResetCnt++;

	return 0;
}

/****************************************************************
 *
 * Work queue functios
 *
 ****************************************************************/

/*
 * Work queue function for MCU ready
 *	This is called by bbdpl when MCU is ready and then
 *	initialize MCU

 * @work:	work structure
 *
 * @return:	none
 */
/*
 * crownlte S2 (Sol R7 #1): fresh per-sensor "last event" stamps, so
 * check_wait_event() never judges a session by the previous one's events.
 * comm_mutex held.
 */
static void ssp_bbd_fresh_wait_stamps(struct ssp_data *data)
{
	u64 now = get_current_timestamp();
	int i;

	for (i = 0; i < SENSOR_MAX; i++)
		data->LastSensorTimeforReset[i] = now;
}

void bbd_mcu_ready_work_func(struct work_struct *work)
{
	struct ssp_data *data = container_of(work,
					struct ssp_data, work_bbd_mcu_ready);
	int ret = 0;
	int retries = 0;
	unsigned int gen = READ_ONCE(data->mcu_ready_gen);


	if (data->vdd_mcu_1p8_name != NULL) {
		//clean_pending_list(data);
		ret = wait_for_completion_timeout(&data->hub_data->mcu_init_done, COMPLETION_TIMEOUT);
		if (unlikely(!ret))
			pr_err("[SSPBBD] Sensors of MCU are not ready!\n");
		else
			pr_err("[SSPBBD] Sensors of MCU are ready!\n");
	} else
		msleep(1000); //this model doesn't vdd divided

	dprint("MCU is ready.(work_queue)\n");

	/* crownlte S2: the calibration import closes before the first init */
	crownlte_shub_s2_cal_seal("first hub init");

	/*
	 * crownlte S2 (Sol R5 #3): enable SSP only for the session that reported
	 * ESW:READY; the generation check and the enable are atomic with
	 * ssp_bbd_session_retired() (both under comm_mutex).
	 */
	mutex_lock(&data->comm_mutex);
	if (gen != data->shub_gen || data->torn_down) {
		mutex_unlock(&data->comm_mutex);
		pr_info("[SSPBBD] MCU-ready work of an ended hub session dropped\n");
		return;
	}
	clean_pending_list(data);
	ssp_enable(data, true);
	mutex_unlock(&data->comm_mutex);
retries:
	if (READ_ONCE(data->shub_gen) != gen) {
		pr_info("[SSPBBD] hub session ended during MCU init: stopped\n");
		return;
	}
	ret = initialize_mcu(data);
	if (ret != SUCCESS) {
		mdelay(100);
		if (++retries > 3) {
			pr_err("[SSPBBD] fail to initialize mcu\n");
			/*
			 * crownlte S2 (Sol R7 #1): only for its own session;
			 * a stale work leaves SSP and reset state alone
			 */
			mutex_lock(&data->comm_mutex);
			if (gen == data->shub_gen) {
				ssp_enable(data, false);
				data->resetting = false;
			} else {
				pr_info("[SSPBBD] MCU init give-up of an ended hub session: no state change\n");
			}
			mutex_unlock(&data->comm_mutex);
			return;
		}
		goto retries;
	}
	dprint("mcu is initiialized (retries=%d)\n", retries);

#ifdef CONFIG_SENSORS_SSP_HIFI_BATCHING
	/* initialize variables for timestamp */
	ssp_reset_batching_resources(data);
#endif

	/* recover previous state */
	sync_sensor_state(data);
	ssp_sensorhub_report_notice(data, MSG2SSP_AP_STATUS_RESET);

	if (data->uLastAPState != 0)
		ssp_send_cmd(data, data->uLastAPState, 0);
	if (data->uLastResumeState != 0)
		ssp_send_cmd(data, data->uLastResumeState, 0);

	/*
	 * crownlte S2 (Sol R7 #1): the hub of this session is up. Only for its
	 * own generation (checked under comm_mutex, which the generation bump
	 * holds); then check_wait_event() starts from fresh stamps.
	 */
	mutex_lock(&data->comm_mutex);
	if (gen == data->shub_gen) {
		ssp_bbd_fresh_wait_stamps(data);
		data->resetting = false;
	} else {
		pr_info("[SSPBBD] MCU init completion of an ended hub session: no state change\n");
	}
	mutex_unlock(&data->comm_mutex);
}

/*
 * crownlte S2 (Sol R5 #3): called by bbd_session_retired() (session mutex
 * held) before the BBD rings and the relay ring are cleared. Under
 * comm_mutex (which every SSP transfer holds while it queues bytes for
 * lhd): bump the generation and disable SSP, so no transfer queues anything
 * after this and queued MCU-ready work of the old session cannot enable it
 * again. A pending MCU-ready work item is cancelled; a running one stops at
 * its next generation check. Hub resets (reset work, debug work) check the
 * generation under comm_mutex together with their side effects
 * (reset_mcu_gen(), Sol R6 #1), so a running one cannot outlive this; the
 * MCU-ready work's completion likewise (Sol R7 #1). Works queued by the old
 * hub's messages carry its generation (Sol R7 audit).
 */
void ssp_bbd_session_retired(void *ssp_data)
{
	struct ssp_data *data = ssp_data;

	/* wake a transfer waiting for an answer of the old hub (it holds comm_mutex) */
	clean_pending_list(data);
	/*
	 * Sol R8 S1: also the request whose answer was half received (the RX
	 * worker that assembles answers is drained already)
	 */
	mutex_lock(&ssp_pkt_lock);
	ssp_pkt_drop_locked(data, "hub session change");
	mutex_unlock(&ssp_pkt_lock);
	mutex_lock(&data->comm_mutex);
	data->shub_gen++;
	ssp_enable(data, false);
	/*
	 * Sol R6 #1: the old session's reset triggers end here. The hub counts
	 * as resetting until the next session's MCU-ready work has initialised
	 * it (that work clears the flag), so the debug and reset works do not
	 * act on the new lhd for counters or timeouts of the old one.
	 */
	data->resetting = true;
	data->uTimeOutCnt = 0;
	data->uComFailCnt = 0;
	data->mcuAbnormal = false;
	/*
	 * Sol R7: nothing the old hub left behind reaches the next session.
	 * The RX worker that parses hub packets (bcm_rxtx_work_func ->
	 * bbd_parse_asic_data -> callback_bbd_on_packet) was drained by
	 * bcm_spi_session_retired() / the ttyBCM release before this.
	 */
	data->pktErrCnt = 0;
	ssp_bbd_fresh_wait_stamps(data);
	if (data->hub_data)			/* an unconsumed old INIT_DONE */
		reinit_completion(&data->hub_data->mcu_init_done);
	mutex_unlock(&data->comm_mutex);
	cancel_work(&data->work_bbd_mcu_ready);
	cancel_delayed_work(&data->work_ssp_reset);
	cancel_delayed_work(&data->work_ssp_tiemstamp_sync);
	clean_pending_list(data);
	pr_info("[SSPBBD] SSP stopped for the hub session change (generation %u)\n",
		data->shub_gen);
}

/*
 * R16 (Sol R15-S1): the hub stack is being removed (bbd_teardown(), after
 * the RX side stopped and the PM notifier is gone). SSP off and torn_down
 * under comm_mutex (no MCU-ready work can enable it again), then every SSP
 * timer and work synchronously: the debug timer and work, the MCU-ready
 * work, the packet work, the reset and timestamp-sync works, and the big
 * data tasks on debug_wq. The SSP workqueues stay (flushed, idle) for SSP
 * sysfs/HAL paths, which now only meet a disabled SSP.
 */
void ssp_bbd_teardown(void *ssp_data)
{
	struct ssp_data *data = ssp_data;

	clean_pending_list(data);
	mutex_lock(&data->comm_mutex);
	WRITE_ONCE(data->torn_down, true);	/* R17: read unlocked by the debug timer */
	data->shub_gen++;
	ssp_enable(data, false);
	mutex_unlock(&data->comm_mutex);
#ifdef CONFIG_SENSORS_SSP_HIFI_BATCHING
	ssp_shub_int_release(data);	/* S3: SHUB_INT off and freed */
#endif
#ifdef CONFIG_SSP_MOTOR_CALLBACK
	ssp_motor_unregister(data);	/* S3: haptics no longer queue; drained */
#endif
	/* R17 (Sol R16-S2): timer_shutdown_sync: an enable_irq store or a resume
	 * cannot re-arm it (enable_debug_timer() also checks torn_down) */
	shutdown_debug_timer(data);		/* + cancel_work_sync */
	cancel_work_sync(&data->work_bbd_mcu_ready);
	cancel_work_sync(&data->work_bbd_on_packet);
	cancel_delayed_work_sync(&data->work_ssp_reset);
	cancel_delayed_work_sync(&data->work_ssp_tiemstamp_sync);
	if (data->debug_wq)
		flush_workqueue(data->debug_wq);	/* big-data tasks */
#ifdef CONFIG_SENSORS_SSP_HIFI_BATCHING
	if (data->batch_wq)
		flush_workqueue(data->batch_wq);
#endif
	clean_pending_list(data);
}

/*
 * This work queue function starts from alarm callback function
 *
 * @work:	work structure
 *
 * @return:	none
 */
/* the timeout for getting data from bbdpl */
#define BBD_PULL_TIMEOUT	1000

#define MAX_SSP_DATA_SIZE	(4*BBD_MAX_DATA_SIZE)
unsigned char rBuff[MAX_SSP_DATA_SIZE] = {-1};

extern s64 get_sensor_time_delta_us(void);
void bbd_on_packet_work_func(struct work_struct *work)
{
	struct ssp_data *data = container_of(work,
					struct ssp_data, work_bbd_on_packet);
	unsigned short chLength = 0, msg_options = 0;
	unsigned char msg_type = 0;
	int iRet = 0;
	unsigned char *pData = NULL, *p, *q;
	int nDataLen = 0;
	u64 timestamp;

	iRet = bbd_pull_packet(rBuff, sizeof(rBuff), BBD_PULL_TIMEOUT);
	if (iRet <= 0) {
		/* This is not error condition because previous run
		 * of this function may have read all packets from BBD
		 * This happens if this work function is scheduled
		 * while it starts running.
		 */
		return;
	}

	p = rBuff;
	q = rBuff + iRet;/* q points end of currently received data bytes */

process_one:
	DEBUG_SHOW_HEX_RECV(p, 4);

	memcpy(&msg_options, p, 2); p += 2;
	msg_type = msg_options & SSP_SPI_MASK;
	memcpy(&chLength, p, 2); p += 2;
	pData = p; /* pData points current frame's data */
	if (msg_type == AP2HUB_READ || msg_type == HUB2AP_WRITE)
		p += chLength;	/* now p points next frame */

	nDataLen = q - pData;

	/* wait until we receive full frame */
	while (q < p && q < rBuff+sizeof(rBuff)) {
		iRet = bbd_pull_packet(q, rBuff+sizeof(rBuff)-q,
					BBD_PULL_TIMEOUT);
		if (iRet <= 0) {
			pr_err("[SSP]: %s bbd_pull_packet fail 2!! (iRet=%d)\n", __func__, iRet);
			return;
		}
		q += iRet;
		nDataLen += iRet;
	}

	switch (msg_type) {
	case AP2HUB_READ:
	case AP2HUB_WRITE:
		mutex_lock(&data->pending_mutex);
		if (!list_empty(&data->pending_list)) {
			struct ssp_msg *msg, *n;
			bool found = false;

			list_for_each_entry_safe(msg, n, &data->pending_list, list) {
				if (msg->options == msg_options) {
					list_del(&msg->list);
					found = true;
					break;
				}
			}

			if (!found) {
				pr_err("[SSP]: %s %d - Not match error\n",
					__func__, msg_options);
				goto exit;
			}

			if (msg->dead && !msg->free_buffer) {
				msg->buffer = kzalloc(msg->length, GFP_KERNEL);
				msg->free_buffer = 1;
			} /* For dead msg, make a temporary buffer to read. */

			if (msg->buffer == NULL) {
				pr_err("[SSPBBD]: %s() : msg->buffer is NULL\n",
					__func__);
				goto exit;
			}
			if (msg_type == AP2HUB_READ) {
				if (nDataLen <= 0) {
					dprint("Waiting 2nd message...(msg=%pK, length=%d)\n",
						msg, msg->length);
					iRet = bbd_pull_packet(msg->buffer, msg->length,
								BBD_PULL_TIMEOUT);
					dprint("Received 2nd message. (iRet=%d)\n", iRet);
				} else {
					memcpy(msg->buffer, pData, msg->length);
					nDataLen -= msg->length;
				}
				DEBUG_SHOW_HEX_RECV(msg->buffer, msg->length);
			}
			if (msg_type == AP2HUB_WRITE) {
				iRet = bbd_send_packet(msg->buffer, msg->length);
				if (iRet <= 0) {
					pr_err("[SSP]: %s bbd_send_packet fail!!(AP2HUB_WRITE)\n",
						 __func__);
					goto exit;
				}

				DEBUG_SHOW_HEX_SEND(msg->buffer, msg->length);

				if (msg_options & AP2HUB_RETURN) {
					msg->options = AP2HUB_READ | AP2HUB_RETURN;
					msg->length = 1;
					list_add_tail(&msg->list, &data->pending_list);
					goto exit;
				}
			}
			if (msg->done != NULL && !completion_done(msg->done)) {
				dprint("complete(mg->done)\n");
				complete(msg->done);
			}
			if (msg->dead_hook != NULL)
				*(msg->dead_hook) = true;

			clean_msg(msg);
		} else
			pr_err("[SSP]List empty error(%d)\n", msg_type);
exit:
		mutex_unlock(&data->pending_mutex);
		break;
	case HUB2AP_WRITE:
		{
		char *buffer = kzalloc(chLength, GFP_KERNEL);

		if (nDataLen <= 0) {
			dprint("Waiting 2nd message...(chLength=%d)\n", chLength);
			iRet = bbd_pull_packet(buffer, chLength, BBD_PULL_TIMEOUT);
			dprint("Received 2nd message. (iRet=%d)\n",  iRet);
		} else {
			memcpy(buffer, pData, chLength);
			iRet = chLength;
		}
		DEBUG_SHOW_HEX_RECV(buffer, chLength);
		if (iRet < 0)
			pr_err("[SSP] %s bbd_pull_packet fail.(iRet=%d)\n", __func__, iRet);
		else {
			timestamp = get_current_timestamp();
			data->timestamp = timestamp;
			parse_dataframe(data, buffer, chLength);
		}
		kfree(buffer);
		break;
		}
	default:
		pr_err("[SSP]No type error(%d)\n", msg_type);
		break;
	}

	if (iRet < 0)
		pr_err("[SSP]: %s - MSG2SSP_SSD error %d\n", __func__, iRet);

	if (p < q)
		goto process_one;
}

#define reset_ssp_pkt() \
do { \
	ssp_pkt.rxlen = 0; \
	ssp_pkt.required = 4; \
	ssp_pkt.state = WAITFOR_PKT_HEADER; \
	ssp_pkt.discard = false; \
} while (0)

static inline struct ssp_msg *bbd_find_ssp_msg(struct ssp_data *data)
{
	struct ssp_msg *msg, *n, *found = NULL;
	bool empty;

	/*
	 * crownlte S2 (Sol R8): take the request and prepare its buffer under
	 * pending_mutex (its waiter's timeout path runs under it too). A request
	 * that cannot take an answer is aborted, never left detached.
	 */
	mutex_lock(&data->pending_mutex);
	empty = list_empty(&data->pending_list);
	list_for_each_entry_safe(msg, n, &data->pending_list, list) {
		if (msg->options == ssp_pkt.opts) {
			list_del(&msg->list);
			found = msg;
			break;
		}
	}
	if (found && found->length == 0) {
		pr_err("[SSPBBD]: %s() : request without a length\n", __func__);
		ssp_msg_abort_locked(found);
		found = NULL;
	} else if (found && found->dead && !found->free_buffer) {
		/* its waiter is gone: read into a buffer of our own (NULL: discard) */
		found->buffer = kzalloc(found->length, GFP_KERNEL);
		found->free_buffer = found->buffer != NULL;
	}
	mutex_unlock(&data->pending_mutex);
	if (found)
		return found;

	/* crownlte S2 (Sol R9-S2): rate-limited; the caller skips the answer */
	pr_err_ratelimited("[SSP] %s: no request for hub answer opts %d (%s)\n",
			   __func__, ssp_pkt.opts, empty ? "list empty" : "not matched");
	reset_ssp_pkt();

	return NULL;
}

static inline void bbd_complete_ssp_msg(struct ssp_data *data, struct ssp_msg *msg)
{
	if (msg->done != NULL && !completion_done(msg->done)) {
		dprint("complete(mg->done)\n");
		complete(msg->done);
	}
	if (msg->dead_hook != NULL)
		*(msg->dead_hook) = true;

	clean_msg(msg);
}

static inline void bbd_send_timestamp(void)
{
		struct ssp_msg msg;
		unsigned char *bmsg = kzalloc(SSP_INSTRUCTION_PACKET + sizeof(s64), GFP_KERNEL);
		s64 timestamp = ktime_get_boottime_ns();

		memset(&msg, 0, sizeof(struct ssp_msg));
		msg.cmd = MSG2SSP_INST_CURRENT_TIMESTAMP; //you should modify this to proper command
		msg.options = AP2HUB_WRITE;
		msg.length = sizeof(s64);

		memcpy(bmsg, &msg, SSP_INSTRUCTION_PACKET);
		memcpy(bmsg + SSP_INSTRUCTION_PACKET, &timestamp, sizeof(s64));

		bbd_send_packet(bmsg, SSP_INSTRUCTION_PACKET + sizeof(s64));

		kfree(bmsg);
}

static int count = 1;

static int __callback_bbd_on_packet(void *ssh_data, const char *buf, size_t size)
{
	struct ssp_data *data = (struct ssp_data *)ssh_data;
	/*
	 *static char *str_state[] = {
	 *        "WAITFOR_PKT_HEADER",
	 *        "WAITFOR_PKT_COMPLETE"
	 *};
	 */

	int idx = 0;
	struct ssp_msg *msg;

	   /*
	    *printk("%s() sensor time delta:%lld\n", __func__,
	    *             get_sensor_time_delta_us());
	    */
	while (idx < size) {
		s32 remain = size - idx;
		s32 required = 0;

		/*
		 *printk("[SSPBBD] %s rxlen:%d, required:%d, remain:%d\n",
		 *        str_state[ssp_pkt.state], ssp_pkt.rxlen,
		 *        ssp_pkt.required, remain);
		 */

		required = (remain < ssp_pkt.required) ?
				remain : ssp_pkt.required;

		//BUG_ON(ssp_pkt.rxlen + required >= MAX_SSP_DATA_SIZE);
		if (!ssp_pkt.discard) {
			if (ssp_pkt.rxlen + required >= MAX_SSP_DATA_SIZE) {
				/* crownlte S2 (Sol R8): drop it, do not stay stuck or leak */
				ssp_pkt_drop_locked(data, "oversize hub packet");
				return -1;
			}

			memcpy(&ssp_pkt.buf[ssp_pkt.rxlen], buf + idx, required);
			ssp_pkt.rxlen += required;
		}
		ssp_pkt.required -= required;
		idx += required;

		//BUG_ON(ssp_pkt.required < 0);
		if (ssp_pkt.required)
			continue;

		switch (ssp_pkt.state) {
		case WAITFOR_PKT_HEADER:
			/* header completed */
			DEBUG_SHOW_HEX_RECV(ssp_pkt.buf, 4);
			memcpy(&ssp_pkt.opts, ssp_pkt.buf, 2);
			ssp_pkt.type = ssp_pkt.opts & SSP_SPI_MASK;

			switch (ssp_pkt.type) {
			case AP2HUB_READ: {
				u16 len, req = 0;

				/* answer header: opts (2 bytes), payload length (2 bytes) */
				memcpy(&len, &ssp_pkt.buf[2], 2);
				msg = bbd_find_ssp_msg(data);
				if (msg && len != msg->length) {
					/*
					 * crownlte S2 (X1): the answer's own length decides
					 * where the next header starts; the request fails
					 * (shorter or longer: no partial data to the caller)
					 */
					req = msg->length;
					mutex_lock(&data->pending_mutex);
					ssp_msg_abort_locked(msg);
					mutex_unlock(&data->pending_mutex);
					msg = NULL;
					ssp_pkt_badlen++;
					pr_err_ratelimited("[SSPBBD] hub answer length %u, request %u (opts %d): request failed, answer skipped (%u so far)\n",
							   len, req, ssp_pkt.opts, ssp_pkt_badlen);
				} else if (!msg) {
					/*
					 * crownlte S2 (Sol R9-S2): an answer without a
					 * request (e.g. its request timed out): skip its
					 * payload (length in the header) and go on with the
					 * next header; 4.9 threw away the rest of the chunk
					 * and parsed the payload as headers
					 */
					ssp_pkt_unmatched++;
					pr_err_ratelimited("[SSPBBD] unmatched hub answer skipped (opts %d, %u bytes; %u so far)\n",
							   ssp_pkt.opts, len, ssp_pkt_unmatched);
				}
				if (!msg) {
					/*
					 * Sol R10-S1: always back to "4 fresh header bytes"
					 * first (the mismatch path still had required == 0
					 * and would reprocess this header); a payload, if
					 * any, is then skipped in discard mode
					 */
					reset_ssp_pkt();
					if (len) {
						ssp_pkt.state = WAITFOR_PKT_COMPLETE;
						ssp_pkt.type = AP2HUB_READ;
						ssp_pkt.msg = NULL;
						ssp_pkt.discard = true;
						ssp_pkt.required = len;
					}
					break;
				}

				ssp_pkt.state = WAITFOR_PKT_COMPLETE;
				ssp_pkt.msg = msg;
				ssp_pkt.required = msg->length;
				break;
			}
			case HUB2AP_WRITE:
				ssp_pkt.state = WAITFOR_PKT_COMPLETE;
				memcpy(&ssp_pkt.required, &ssp_pkt.buf[2], 2);
				if (count++ % 3 == 0)
					bbd_send_timestamp();
				break;
			case AP2HUB_WRITE:
				msg = bbd_find_ssp_msg(data);
				if (!msg) {
					/*
					 * crownlte S2 (Sol R9-S2): no request to send: this
					 * header has no payload, go on with the next header
					 */
					ssp_pkt_unmatched++;
					pr_err_ratelimited("[SSPBBD] unmatched hub write request skipped (opts %d; %u so far)\n",
							   ssp_pkt.opts, ssp_pkt_unmatched);
					break;
				}

				reset_ssp_pkt();
				/*
				 * crownlte S2 (Sol R8): send under pending_mutex, so the
				 * waiter cannot time out and free the buffer meanwhile; a
				 * send failure aborts the request (4.9 leaked it)
				 */
				mutex_lock(&data->pending_mutex);
				/* its waiter left (dead): nothing valid to send */
				/*
				 * Sol R9-S1: bbd_send_packet() returns 0 when the
				 * sensor ring is full; only the whole packet (payload +
				 * 2-byte size) counts. Otherwise abort now: the waiter
				 * fails at once (a RETURN request too, it is not
				 * queued for an answer that cannot come).
				 */
				if (msg->dead || !msg->buffer ||
				    bbd_send_packet(msg->buffer, msg->length) !=
				    (ssize_t)msg->length + 2) {
					pr_err("[SSP]: %s bbd_send_packet failed(AP2HUB_WRITE)\n", __func__);
					ssp_msg_abort_locked(msg);
				} else if (ssp_pkt.opts & AP2HUB_RETURN) {
					DEBUG_SHOW_HEX_SEND(msg->buffer, msg->length);
					msg->options = AP2HUB_READ | AP2HUB_RETURN;
					msg->length = 1;
					list_add_tail(&msg->list, &data->pending_list);
				} else {
					DEBUG_SHOW_HEX_SEND(msg->buffer, msg->length);
					bbd_complete_ssp_msg(data, msg);
				}
				mutex_unlock(&data->pending_mutex);
				break;
			default:
				pr_err("[SSP]No type error(%d)\n", ssp_pkt.type);
				print_hex_dump(KERN_INFO, "[SSP] : ",
						DUMP_PREFIX_NONE, 16, 1, ssp_pkt.buf, 4, true);
				reset_ssp_pkt();
				return -1;
			}
			ssp_pkt.rxlen = 0;
			break;
		case WAITFOR_PKT_COMPLETE:
			/* packet completed!! */
			switch (ssp_pkt.type) {
			case AP2HUB_READ:
				//BUG_ON(ssp_pkt.msg == NULL);
				//BUG_ON(ssp_pkt.rxlen != ssp_pkt.msg->length);
				if (ssp_pkt.msg != NULL) {
                    mutex_lock(&data->pending_mutex);

					/* crownlte S2 (Sol R8): NULL: its waiter left, discard */
					if (ssp_pkt.msg->buffer)
						memcpy(ssp_pkt.msg->buffer, ssp_pkt.buf, ssp_pkt.rxlen);
					bbd_complete_ssp_msg(data, ssp_pkt.msg);

                    mutex_unlock(&data->pending_mutex);
					ssp_pkt.msg = NULL;
				}
				break;
			case HUB2AP_WRITE:
				DEBUG_SHOW_HEX_RECV(ssp_pkt.buf, ssp_pkt.rxlen);
				data->timestamp = get_current_timestamp();
				parse_dataframe(data, ssp_pkt.buf, ssp_pkt.rxlen);
				break;
			default:
				BUG_ON(true);
				break;
			}
			reset_ssp_pkt();
			break;
		}
	}
	return 0;
}

int callback_bbd_on_packet(void *ssh_data, const char *buf, size_t size)
{
	int ret;

	mutex_lock(&ssp_pkt_lock);
	ret = __callback_bbd_on_packet(ssh_data, buf, size);
	mutex_unlock(&ssp_pkt_lock);
	return ret;
}
