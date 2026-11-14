/*
 * Copyright 2014 Broadcom Corporation
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 2, as
 * published by the Free Software Foundation (the "GPL").
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * The BBD (Broadcom Bridge Driver)
 *
 * tabstop = 8
 */

#include <linux/module.h>
#include <soc/samsung/crownlte_loglimit.h>
#include <linux/moduleparam.h>
#include <linux/device.h>
#include <linux/cdev.h>
#include <linux/sched.h>
#include <linux/poll.h>
#include <linux/wait.h>
#include <linux/delay.h>
#include <linux/circ_buf.h>
#include <linux/fs.h>
#include <linux/suspend.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/pid.h>
#include <linux/sched/signal.h>
#include <linux/string.h>
#include <linux/ktime.h>
#include <soc/samsung/crownlte_backoff.h>
#include <crypto/sha2.h>
#include <linux/hex.h>
#include <linux/mm.h>
#include "bbd.h"
#include "../crownlte_shub_s2.h"

#ifdef CONFIG_SENSORS_SSP
#include <linux/spi/spi.h>	//Needs because SSP is tightly coupled with SPI
#endif

#ifdef CONFIG_BCM_GPS_SPI_DRIVER
extern bool ssi_dbg;
extern bool ssi_dbg_pzc;
extern bool ssi_dbg_rng;
#endif

void bbd_log_hex(const char *pIntroduction, const unsigned char *pData, unsigned long ulDataLen);

//--------------------------------------------------------------
//
//			   BBD device struct
//
//--------------------------------------------------------------
#define BBD_BUFF_SIZE (PAGE_SIZE*2)
struct bbd_cdev_priv {
	const char *name;
	struct cdev *dev;			/* char device (R17: cdev_alloc()) */
	bool busy;
	struct circ_buf read_buf;		/* LHD reads from BBD */
	struct mutex lock;			/* Lock for read_buf */
	char _read_buf[BBD_BUFF_SIZE];		/* LHD reads from BBD */
	char write_buf[BBD_BUFF_SIZE];		/* LHD writes into BBD */
	wait_queue_head_t poll_wait;		/* for poll */
};

#define CONFIG_LHD_KILLER

struct lhd_killer {
	bool enabled;
	long timeout_sec;

	struct pid *lhd;		/* tgid of the lhd that opened bbd_sensor */
	bool resetting;
	unsigned int kernel_resets;	/* allowed so far (log only; R13 F4 rate limit) */

	bool timer_enabled;
	struct timer_list timer;
	struct work_struct work;
	struct workqueue_struct *workq;
	spinlock_t lock;

	/*
	 * R13-S1 (R14): a reset the rate limit refused is kept pending and
	 * retried when the backoff ends (retry_work). reset_epoch changes when
	 * the hub restarts, recovers (BBD:PassThru=0, ESW:READY) or the session
	 * changes; a pending reset of an older epoch is dropped.
	 * R15 (Sol R14-S1..S3): reset_mutex (sleepable) guards the epoch, the
	 * pending state, the rate limit, and the whole execution of every
	 * reset (epoch check, on_mcu_reset side effects, SIGKILL or RESET_REQ).
	 */
	struct mutex reset_mutex;
	struct delayed_work retry_work;
	bool reset_pending, reset_pending_noresp;
	unsigned int reset_epoch, reset_pending_epoch;
};

struct bbd_device {
	struct kobject *kobj;			/* for sysfs register */
	const struct class *class;		/* for device_create */
	dev_t devt;				/* dynamic major, minors 0..3 */
	bool patch_ok;				/* G2: bbd_patch[] matches the pin */

	struct bbd_cdev_priv priv[BBD_DEVICE_INDEX];/* individual structures */
	struct wake_lock bbd_wake_lock;
	struct wake_lock patch_wake_lock;
	bool db;				/* debug flag */

	void *ssp_priv;				/* private data pointer */
	bbd_callbacks *ssp_cb;			/* callbacks for SSP */
	/*
	 * R16 (Sol R15-S1): terminal teardown done (ttyBCM removal or a failed
	 * bbd_init()). Set under bbd.lk.reset_mutex, before the timers and works
	 * are drained; no control command, reset, retry or LHD-killer work runs
	 * after it.
	 */
	bool dead;
	bool pm_registered;

	struct lhd_killer lk;
};

/*
 * Character device names of BBD
 */
static const char *bbd_dev_name[BBD_DEVICE_INDEX] = {
	"bbd_shmd",
	"bbd_sensor",
	"bbd_control",
	"bbd_patch",
	//"bbd_ssi_spi_debug"
};

//--------------------------------------------------------------
//
//			   Globals
//
//--------------------------------------------------------------
/*
 * The global BBD device which has all necessary information.
 * It's not beautiful but useful when we debug by Trace32.
 */
static struct bbd_device bbd;
/*
 * Embedded patch file provided as /dev/bbd_patch
 */
static unsigned char bbd_patch[] = {
#if defined(CONFIG_SENSORS_SSP_STAR)
#include "q_os/bbd_patch_file_star.h"
#endif
#if defined(CONFIG_SENSORS_SSP_CROWN)
#include "q_os/bbd_patch_file_crown.h"
#endif
#if defined(CONFIG_SENSORS_SSP_HAECHI)
#include "q_os/bbd_patch_file_haechi.h"
#endif
};

/* Function to push read data into any bbd device's read buf */
ssize_t bbd_on_read(unsigned int minor, const unsigned char *buf, size_t size);

#ifdef DEBUG_1HZ_STAT

static const char *bbd_stat_name[STAT_MAX] = {
	"tx@lhd",
	"tx@ssp",
	"tx@rpc",
	"tx@tl",
	"tx@ssi",
	"rx@ssi",
	"rx@tl",
	"rx@rpc",
	"rx@ssp",
	"rx@lhd"
};

struct bbd_stat stat1hz;

//--------------------------------------------------------------
//
//			   bbd 1hz statistics Functions
//
//--------------------------------------------------------------
static void bbd_init_stat(void)
{
	memset(&stat1hz, 0, sizeof(stat1hz));

	stat1hz.min_rx_lat = (u64)-1;
	stat1hz.min_rx_dur = (u64)-1;
	stat1hz.workq = create_singlethread_workqueue("BBD_1HZ_TICK");
}

static void bbd_exit_stat(void)
{
	bbd_disable_stat();
	if (stat1hz.workq) {
		flush_workqueue(stat1hz.workq);
		destroy_workqueue(stat1hz.workq);
		stat1hz.workq = 0;
	}
}

static void bbd_report_stat(struct work_struct *work)
{
	char buf[512];
	char *p = buf;
	int i;

	p += sprintf(p, "BBD:");
	for (i = 0; i < STAT_MAX; i++)
		p += sprintf(p, " %s=%llu", bbd_stat_name[i],
					stat1hz.stat[i]);
	p += sprintf(p, " rxlat_min=%llu rxlat_max=%llu",
		stat1hz.min_rx_lat, stat1hz.max_rx_lat);
	p += sprintf(p, " rxdur_min=%llu rxdur_max=%llu",
		stat1hz.min_rx_dur, stat1hz.max_rx_dur);

	//report only in case we had SSI traffic
	if (stat1hz.stat[STAT_TX_SSI] || stat1hz.stat[STAT_RX_SSI])
		bbd_on_read(BBD_MINOR_CONTROL, buf, strlen(buf)+1);

	for (i = 0; i < STAT_MAX; i++)
		stat1hz.stat[i] = 0;

	stat1hz.min_rx_lat = (u64)-1;
	stat1hz.min_rx_dur = (u64)-1;
	stat1hz.max_rx_lat = 0;
	stat1hz.max_rx_dur = 0;
}

static void bbd_stat_timer_func(unsigned long p)
{
	if (stat1hz.workq)
		queue_work(stat1hz.workq, &stat1hz.work);
	mod_timer(&stat1hz.timer, jiffies + HZ);
}

void bbd_update_stat(int idx, unsigned int count)
{
	stat1hz.stat[idx] += count;
}

void bbd_enable_stat(void)
{
	if (stat1hz.enabled) {
		pr_info("%s() 1HZ stat already enable. skipping.\n", __func__);
		return;
	}

	INIT_WORK(&stat1hz.work, bbd_report_stat);
	setup_timer(&stat1hz.timer, bbd_stat_timer_func, 0);
	mod_timer(&stat1hz.timer, jiffies + HZ);
	stat1hz.enabled = true;
}

void bbd_disable_stat(void)
{
	if (!stat1hz.enabled) {
		pr_info("%s() 1HZ stat already disabled. skipping.\n", __func__);
		return;
	}
	del_timer_sync(&stat1hz.timer);
	cancel_work_sync(&stat1hz.work);
	stat1hz.enabled = false;
}
#endif /* DEBUG_1HZ_STAT */

#ifdef CONFIG_LHD_KILLER

static int bbd_mcu_reset_locked(bool IsNoResp, bool retry, unsigned int epoch);

/*
 * R15 (Sol R14-S1..S3): bbd.lk.reset_mutex serialises every reset execution
 * (epoch check, rate limit, pending + scheduling, on_mcu_reset side effects,
 * SIGKILL or RESET_REQ) with every epoch bump. The retry work is never
 * cancelled: a stale run finds no pending reset or a changed epoch and does
 * nothing, so a new pending reset can never lose its scheduled run.
 * Lock order: s2_session_mutex -> s2_power_lock -> reset_mutex (session
 * cleanup, hub restart); comm_mutex (reset_mcu_gen()) -> reset_mutex;
 * reset_mutex -> bbd node lock (RESET_REQ), bbd.lk.lock. Nothing holding
 * reset_mutex takes s2_session_mutex, s2_power_lock, xfer_lock (the ttyBCM
 * worker drops it before it resets), ssp_pkt_lock, pending_mutex or
 * comm_mutex. Every taker runs in process context.
 */
static void bbd_reset_retry_work(struct work_struct *work)
{
	mutex_lock(&bbd.lk.reset_mutex);
	if (bbd.lk.reset_pending) {
		bbd.lk.reset_pending = false;
		bbd_mcu_reset_locked(bbd.lk.reset_pending_noresp, true,
				     bbd.lk.reset_pending_epoch);
	}
	mutex_unlock(&bbd.lk.reset_mutex);
}

/*
 * R14/R15: the hub restarted or recovered, or the session changed: a
 * deferred reset no longer applies. Under reset_mutex, so it cannot
 * interleave with a reset in progress; no cancel (see above).
 */
static void bbd_reset_retry_drop(const char *why)
{
	bool was;

	mutex_lock(&bbd.lk.reset_mutex);
	bbd.lk.reset_epoch++;
	was = bbd.lk.reset_pending;
	bbd.lk.reset_pending = false;
	mutex_unlock(&bbd.lk.reset_mutex);
	if (was)
		pr_info("[SSPBBD] bbd: deferred hub reset dropped (%s)\n", why);
}

static void bbd_lk_work(struct work_struct *work)
{
	if (bbd.lk.timer_enabled)
		bbd_mcu_reset(false);
}

static void bbd_lk_timer_func(struct timer_list *t)
{
	/*
	 * R16: the teardown sets dead before its del_timer_sync(), which waits
	 * for a running callback, so a callback that sees !dead is drained and
	 * its work cancelled; any later one (a re-arm racing the teardown)
	 * sees dead and queues nothing.
	 */
	if (bbd.lk.workq && !READ_ONCE(bbd.dead))
		queue_work(bbd.lk.workq, &bbd.lk.work);
}

static void bbd_enable_lk(void)
{
	pr_info("%s timeout:%ld sec\n", __func__, bbd.lk.timeout_sec);
	if (bbd.lk.timer_enabled) {
		pr_info("%s() lhd kill timer aready enabled. reset timer\n", __func__);
		del_timer_sync(&bbd.lk.timer);
	}

	/* Sol R5 #4: work and timer are initialised once (bbd_init_lk) */
	mod_timer(&bbd.lk.timer, jiffies + HZ*bbd.lk.timeout_sec);
	bbd.lk.timer_enabled = true;
}

static void bbd_disable_lk(void)
{
	pr_info("%s\n", __func__);
	if (!bbd.lk.timer_enabled) {
		pr_info("%s() lhd killer already disabled. skipping.\n", __func__);
		return;
	}
	del_timer_sync(&bbd.lk.timer);
	bbd.lk.timer_enabled = false;
}

static void bbd_init_lk(void)
{
	memset(&bbd.lk, 0, sizeof(bbd.lk));
	/* Sol R4: valid from boot, so a session retirement can always cancel them */
	INIT_WORK(&bbd.lk.work, bbd_lk_work);
	timer_setup(&bbd.lk.timer, bbd_lk_timer_func, 0);
	INIT_DELAYED_WORK(&bbd.lk.retry_work, bbd_reset_retry_work);	/* R14 */
	mutex_init(&bbd.lk.reset_mutex);				/* R15 */
	bbd.lk.enabled = true;
	bbd.lk.timeout_sec = 10;
	bbd.lk.workq = create_singlethread_workqueue("BBD_LHD_KILLER");
	spin_lock_init(&bbd.lk.lock);
}

#endif
//--------------------------------------------------------------
//
//	crownlte S2 (Sol R1 #3b): state for the ttyBCM TX policy
//
//--------------------------------------------------------------

/*
 * SSP packets the kernel queued on /dev/bbd_sensor for lhd to relay as
 * IRpcSensorRequest. A request on ttyBCM must equal one of them (with or
 * without the 2-byte size prefix), or be a run of them each with its size
 * prefix (lhd may batch what it read); each entry is used once.
 */
#define BBD_RELAY_SLOTS	64
#define BBD_RELAY_MAX	1024
static struct {
	unsigned short len;	/* 0: free */
	unsigned char buf[BBD_RELAY_MAX];
} bbd_relay[BBD_RELAY_SLOTS];
static unsigned int bbd_relay_next;
static DEFINE_SPINLOCK(bbd_relay_lock);

static void bbd_relay_note(const unsigned char *pkt, size_t len)
{
	unsigned long flags;

	if (len > BBD_RELAY_MAX)
		return;
	spin_lock_irqsave(&bbd_relay_lock, flags);
	memcpy(bbd_relay[bbd_relay_next].buf, pkt, len);
	bbd_relay[bbd_relay_next].len = len;
	bbd_relay_next = (bbd_relay_next + 1) % BBD_RELAY_SLOTS;
	spin_unlock_irqrestore(&bbd_relay_lock, flags);
}

/* caller holds bbd_relay_lock; index of an unused entry equal to p, or -1 */
static int bbd_relay_find(const unsigned char *p, size_t n, bool with_size,
			  const bool *taken)
{
	int i;

	for (i = 0; i < BBD_RELAY_SLOTS; i++) {
		unsigned int len = bbd_relay[i].len;

		if (!len || taken[i])
			continue;
		if (with_size ? (n == len && !memcmp(p, bbd_relay[i].buf, n)) :
				(len > 2 && n == len - 2 && !memcmp(p, bbd_relay[i].buf + 2, n)))
			return i;
	}
	return -1;
}

bool bbd_sensor_req_match(const unsigned char *payload, size_t n)
{
	bool taken[BBD_RELAY_SLOTS] = { false };
	unsigned long flags;
	bool ok = true;
	size_t off = 0;
	int i;

	spin_lock_irqsave(&bbd_relay_lock, flags);
	/* one queued packet, with or without its size prefix */
	i = bbd_relay_find(payload, n, true, taken);
	if (i < 0)
		i = bbd_relay_find(payload, n, false, taken);
	if (i >= 0) {
		bbd_relay[i].len = 0;
		spin_unlock_irqrestore(&bbd_relay_lock, flags);
		return true;
	}
	/* or a run of queued packets, each with its size prefix: all or nothing */
	while (ok && off < n) {
		size_t len;

		if (n - off < 2) {
			ok = false;
			break;
		}
		len = 2 + (payload[off] | (payload[off + 1] << 8));
		if (len > n - off) {
			ok = false;
			break;
		}
		i = bbd_relay_find(payload + off, len, true, taken);
		if (i < 0)
			ok = false;
		else
			taken[i] = true;
		off += len;
	}
	if (ok && n)
		for (i = 0; i < BBD_RELAY_SLOTS; i++)
			if (taken[i])
				bbd_relay[i].len = 0;
	spin_unlock_irqrestore(&bbd_relay_lock, flags);
	return ok && n;
}

/*
 * Patch download window: opened by lhd's "BBD:PassThru=1", closed by
 * "BBD:PassThru=0" or when ttyBCM closes. Large internal transport packets
 * (the ROM firmware downloader's data) are only accepted inside it, after
 * lhd opened /dev/bbd_patch in it, and up to BBD_PATCH_SIZE bytes in all.
 * Each data packet is also compared with the decoded pinned blob at the next
 * sequential offset, after a header of k bytes (0..31, learned from the first
 * match of >= 16 data bytes and then fixed; later packets may be shorter,
 * see bbd_blob_follow()). Default: measure only (the downloader's packet
 * format is not documented). With DT samsung,shub-patch-enforce on the hub
 * node: a data packet that does not continue the pinned blob at the expected
 * offset is refused (Sol R2 / owner request; enable only after a hardware
 * log showed "format: ordered slice of the pinned blob").
 */
static struct {
	bool open, patch_seen;
	size_t bytes, cursor, first_miss_len;
	int hdr;			/* learned header length, -1 unknown */
	unsigned int packets, matched, missed;
} bbd_dlw;
static bool bbd_patch_enforce;
static DEFINE_SPINLOCK(bbd_dlw_lock);
/*
 * R13 F2: the vendor lhd sends the patch as ordinary RPC frames, not as
 * large internal packets, so the window also measures every RPC id it sees
 * (frames, bytes, and how far the id's data follows the pinned blob).
 */
#define BBD_DLW_RPC_IDS	64
static struct {
	unsigned int frames, matched;
	size_t bytes, cursor;
	int hdr, skip;		/* learned payload header, blob bytes skipped per frame */
} bbd_dlw_rpc[BBD_DLW_RPC_IDS];
static unsigned int bbd_dlw_rpc_other;
static unsigned char *bbd_blob;		/* decoded <Blob=...> of bbd_patch[] */
static size_t bbd_blob_len;

static void bbd_dlw_open(void)
{
	int i;

	spin_lock(&bbd_dlw_lock);
	memset(&bbd_dlw, 0, sizeof(bbd_dlw));
	bbd_dlw.hdr = -1;
	bbd_dlw.open = true;
	memset(bbd_dlw_rpc, 0, sizeof(bbd_dlw_rpc));
	for (i = 0; i < BBD_DLW_RPC_IDS; i++)
		bbd_dlw_rpc[i].hdr = -1;
	bbd_dlw_rpc_other = 0;
	spin_unlock(&bbd_dlw_lock);
	pr_info("[SSPBBD] bbd: patch download window open\n");
}

void bbd_dlw_close(const char *why)
{
	/*
	 * Sol R13-S3: every counter is snapshot in one bbd_dlw_lock hold (a
	 * concurrent PassThru=1 cannot reset some of them in between) and
	 * printed outside it; the snapshot buffer is serialised by
	 * bbd_dlw_report_mutex (all callers sleep: lhd control write, ttyBCM
	 * release, session cleanup).
	 */
	static DEFINE_MUTEX(bbd_dlw_report_mutex);
	static struct {
		unsigned int frames, matched;
		size_t bytes, cursor;
		int hdr, skip;
	} snap[BBD_DLW_RPC_IDS];
	unsigned int packets, matched, missed, other;
	size_t bytes, cursor, miss_len;
	bool was;
	int i, hdr;

	mutex_lock(&bbd_dlw_report_mutex);
	spin_lock(&bbd_dlw_lock);
	was = bbd_dlw.open;
	bytes = bbd_dlw.bytes;
	cursor = bbd_dlw.cursor;
	miss_len = bbd_dlw.first_miss_len;
	packets = bbd_dlw.packets;
	matched = bbd_dlw.matched;
	missed = bbd_dlw.missed;
	hdr = bbd_dlw.hdr;
	for (i = 0; i < BBD_DLW_RPC_IDS; i++) {
		snap[i].frames = bbd_dlw_rpc[i].frames;
		snap[i].matched = bbd_dlw_rpc[i].matched;
		snap[i].bytes = bbd_dlw_rpc[i].bytes;
		snap[i].cursor = bbd_dlw_rpc[i].cursor;
		snap[i].hdr = bbd_dlw_rpc[i].hdr;
		snap[i].skip = bbd_dlw_rpc[i].skip;
	}
	other = bbd_dlw_rpc_other;
	bbd_dlw.open = false;
	bbd_dlw.patch_seen = false;
	spin_unlock(&bbd_dlw_lock);
	if (!was) {
		mutex_unlock(&bbd_dlw_report_mutex);
		return;
	}
	pr_info("[SSPBBD] bbd: patch download window closed (%s): %u internal data packets, %zu bytes; %u matched the pinned blob (header %d bytes), %u did not (first %zu bytes); next blob offset %zu of %zu; mode %s\n",
		why, packets, bytes, matched, hdr, missed, miss_len, cursor,
		bbd_blob_len, bbd_patch_enforce ? "enforce" : "measure-only");
	pr_info("[SSPBBD] bbd: patch download format: %s\n",
		packets && matched == packets && cursor == bbd_blob_len ?
		"ordered slice of the pinned blob (enforce mode can be enabled)" :
		"not shown to be an ordered slice of the pinned blob");
	/* R13 F2: what lhd actually sent in the window, per RPC id */
	for (i = 0; i < BBD_DLW_RPC_IDS; i++)
		if (snap[i].frames)
			pr_info("[SSPBBD] bbd: patch window rpc id %d: %u frames, %zu data bytes; %u followed the pinned blob (header %d, blob skip %d per frame), blob offset %zu of %zu%s\n",
				i, snap[i].frames, snap[i].bytes, snap[i].matched,
				snap[i].hdr, snap[i].skip, snap[i].cursor, bbd_blob_len,
				snap[i].cursor == bbd_blob_len &&
				snap[i].matched == snap[i].frames ?
				": the whole patch, in order" : "");
	if (other)
		pr_info("[SSPBBD] bbd: patch window: %u rpcs with ids >= %d\n",
			other, BBD_DLW_RPC_IDS);
	mutex_unlock(&bbd_dlw_report_mutex);
}

void bbd_dlw_note_rpc(unsigned int id, const unsigned char *p, size_t n)
{
	spin_lock(&bbd_dlw_lock);
	if (bbd_dlw.open && bbd_dlw.patch_seen) {
		if (id < BBD_DLW_RPC_IDS) {
			bbd_dlw_rpc[id].frames++;
			bbd_dlw_rpc[id].bytes += n;
			if (n && bbd_blob_follow_rec(bbd_blob, bbd_blob_len,
						     &bbd_dlw_rpc[id].cursor,
						     &bbd_dlw_rpc[id].hdr,
						     &bbd_dlw_rpc[id].skip, p, n) >= 0)
				bbd_dlw_rpc[id].matched++;
		} else {
			bbd_dlw_rpc_other++;
		}
	}
	spin_unlock(&bbd_dlw_lock);
}

/* Sol R4: see bbd.h */
void bbd_session_retired(void)
{
	unsigned long flags;
	struct pid *old;
	int minor, i;

	/*
	 * Sol R5 #3: first stop every SSP producer and invalidate queued
	 * MCU-ready work, so nothing refills the rings or the relay ring below.
	 */
	if (bbd.ssp_priv)
		ssp_bbd_session_retired(bbd.ssp_priv);

	/* sensor, control and patch (Sol R6 #2) pollers see the change */
	for (minor = BBD_MINOR_SENSOR; minor < BBD_DEVICE_INDEX; minor++) {
		mutex_lock(&bbd.priv[minor].lock);
		bbd.priv[minor].busy = false;
		bbd.priv[minor].read_buf.head = bbd.priv[minor].read_buf.tail = 0;
		mutex_unlock(&bbd.priv[minor].lock);
		wake_up(&bbd.priv[minor].poll_wait);
	}
#ifdef CONFIG_LHD_KILLER
	/* Sol R5 #4: always stopped, armed or not, before a new lhd is authorised */
	del_timer_sync(&bbd.lk.timer);	/* initialised in bbd_init_lk() */
	bbd.lk.timer_enabled = false;
	cancel_work_sync(&bbd.lk.work);
	bbd_reset_retry_drop("hub session change");	/* R14 */
#endif
	spin_lock(&bbd.lk.lock);
	old = bbd.lk.lhd;
	bbd.lk.lhd = NULL;
	bbd.lk.resetting = false;
	spin_unlock(&bbd.lk.lock);
	put_pid(old);

	spin_lock_irqsave(&bbd_relay_lock, flags);
	for (i = 0; i < BBD_RELAY_SLOTS; i++)
		bbd_relay[i].len = 0;
	spin_unlock_irqrestore(&bbd_relay_lock, flags);

	bbd_dlw_close("session retired or ended");
	/*
	 * R17: a patch download the ended lhd started (BBD:SSI_PATCH_BEGIN)
	 * never sends its ESW:READY/NOTREADY: do not let it block suspend
	 */
	if (wake_lock_active(&bbd.patch_wake_lock))
		wake_unlock(&bbd.patch_wake_lock);
	pr_info("[SSPBBD] bbd: state reset for the next session (nodes free, rings empty, LHD killer idle)\n");
}

/*
 * crownlte S2 (Sol R8 S3): the hub restarts within a session (powered on, or
 * a patch download starts): RX decoder link state and the SSP answer
 * assembler start again. No lock held by the caller.
 */
void bbd_hub_restarted(const char *why)
{
	bbd_reset_retry_drop(why);	/* R14: the hub restarts anyway */
	/* Sol R9-S4: decoder and assembler reset in one xfer_lock section */
	bcm_spi_hub_restarted(why, bbd.ssp_priv ? ssp_bbd_link_restarted : NULL,
			      bbd.ssp_priv);
}

static void bbd_dlw_patch_opened(void)
{
	spin_lock(&bbd_dlw_lock);
	if (bbd_dlw.open)
		bbd_dlw.patch_seen = true;
	spin_unlock(&bbd_dlw_lock);
}

int bbd_dlw_account(const unsigned char *p, size_t n, const char **why)
{
	int ret = 0, hit;

	spin_lock(&bbd_dlw_lock);
	if (!bbd_dlw.open) {
		*why = "internal data packet outside the patch download window, len";
		ret = -EACCES;	/* R13 F2: a TX content rule (audit by default) */
	} else if (!bbd_dlw.patch_seen) {
		*why = "internal data packet before lhd opened /dev/bbd_patch, len";
		ret = -EACCES;
	} else if (bbd_dlw.bytes + n > BBD_PATCH_SIZE) {
		*why = "patch download window byte budget exceeded, len";
		ret = -EACCES;
	} else {
		/* Sol R3 #3: bbd_rpc_lh.c, host-tested incl. short tails */
		hit = bbd_blob_follow(bbd_blob, bbd_blob_len, &bbd_dlw.cursor,
				      &bbd_dlw.hdr, p, n);
		if (hit >= 0) {
			bbd_dlw.matched++;
		} else {
			bbd_dlw.missed++;
			if (!bbd_dlw.first_miss_len)
				bbd_dlw.first_miss_len = n;
			if (bbd_patch_enforce) {
				*why = "download data does not continue the pinned patch, len";
				ret = -EPERM;
			}
		}
		if (!ret) {
			bbd_dlw.bytes += n;
			bbd_dlw.packets++;
		}
	}
	spin_unlock(&bbd_dlw_lock);
	return ret;
}

/* decode "<Blob=" hex up to '>' (newlines skipped); measurement only */
static void bbd_blob_decode(void)
{
	const char *s = strnstr((const char *)bbd_patch, "<Blob=", 4096);
	size_t i, o = 0, max = sizeof(bbd_patch) / 2;
	unsigned char *b;

	if (!s)
		return;
	b = kvmalloc(max, GFP_KERNEL);
	if (!b)
		return;
	s += 6;
	for (i = 0; s + i < (const char *)bbd_patch + sizeof(bbd_patch) && s[i] != '>'; ) {
		int hi, lo;

		if (s[i] == '\n') {
			i++;
			continue;
		}
		hi = hex_to_bin(s[i]);
		lo = hex_to_bin(s[i + 1]);
		if (hi < 0 || lo < 0 || o >= max) {
			kvfree(b);
			return;
		}
		b[o++] = (hi << 4) | lo;
		i += 2;
	}
	bbd_blob = b;
	bbd_blob_len = o;
	pr_info("[SSPBBD] bbd: decoded patch blob %zu bytes (download measurement)\n", o);
}

//--------------------------------------------------------------
//
//			   SHMD Interface Functions
//
//--------------------------------------------------------------

/*
 * bbd_register - Interface function called from SHMD to register itself to BBD
 *
 * @priv: SHMD's private data provided back to SHMD as callback argument
 * @cb: SHMD's functions to be called
 */
void bbd_register(void *priv, bbd_callbacks *cb)
{
	bbd.ssp_priv = priv;
	bbd.ssp_cb = cb;
}
EXPORT_SYMBOL(bbd_register);

/*
 * bbd_send_packet - Interface function called from SHMD to send sensor packet.
 *
 *	 The sensor packet is pushed into /dev/bbd_sensor to be read by gpsd/lhd.
 *	 gpsd/lhd wrap the packet into RPC and sends to chip directly.
 *
 * @buf: buffer containing sensor packet
 * @size: size of sensor packet
 * @return: pushed data length = success
 */
ssize_t bbd_send_packet(unsigned char *buf, size_t size)
{
	struct sensor_pkt {
		unsigned short size;
		unsigned char buf[1022];	/*We assume max SSP packet less than 1KB */
	} __attribute__((__packed__)) pkt;

	if (size > sizeof(pkt.buf))
		return -EINVAL;
	pkt.size = (unsigned short)size;
	memcpy(pkt.buf, buf, size);
	/* crownlte S2: lhd may relay exactly this as an IRpcSensorRequest */
	bbd_relay_note((unsigned char *)&pkt, size + 2);

#ifdef DEBUG_1HZ_STAT
	bbd_update_stat(STAT_TX_SSP, size);
#endif
	return bbd_on_read(BBD_MINOR_SENSOR, (unsigned char *)&pkt, size + 2); /* +2 for pkt.size */
}
EXPORT_SYMBOL(bbd_send_packet);


/*
 * bbd_pull_packet - Interface function called from SHMD to read sensor packet.
 *
 *	 Read packet consists of sensor packet from gpsd/lhd and from BBD.
 *
 * @buf: buffer to receive packet
 * @size:
 * @timeout_ms: if specified, this function waits for sensor packet during given time
 *
 * @return: popped data length = success
 */
ssize_t bbd_pull_packet(unsigned char *buf, size_t size, unsigned int timeout_ms)
{
	struct circ_buf *circ = &bbd.priv[BBD_MINOR_SHMD].read_buf;
	size_t rd_size = 0;

	WARN_ON(!buf);
	WARN_ON(!size);

	if (timeout_ms) {
		int ret = wait_event_interruptible_timeout(
					bbd.priv[BBD_MINOR_SHMD].poll_wait,
					circ->head != circ->tail,
					msecs_to_jiffies(timeout_ms));
		if (!ret)
			return -ETIMEDOUT;
	}

	mutex_lock(&bbd.priv[BBD_MINOR_SHMD].lock);

	/* Copy from circ buffer to linear buffer
	 * Because SHMD's buffer is linear, we may require 2 copies from [tail..end] and [start..head]
	 */
	do {
		size_t cnt_to_end = CIRC_CNT_TO_END(circ->head, circ->tail, BBD_BUFF_SIZE);
		size_t copied = min(cnt_to_end, size);

		memcpy(buf + rd_size, (void *) circ->buf + circ->tail, copied);
		size -= copied;
		rd_size += copied;
		circ->tail = (circ->tail + copied) & (BBD_BUFF_SIZE - 1);

	} while (size > 0 && CIRC_CNT(circ->head, circ->tail, BBD_BUFF_SIZE));

	mutex_unlock(&bbd.priv[BBD_MINOR_SHMD].lock);

	return rd_size;
}
EXPORT_SYMBOL(bbd_pull_packet);

/*
 * bbd_mcu_reset - Interface function called from SHMD to reset chip
 *
 *	  BBD pushes reset request into /dev/bbd_control and actual reset is done by gpsd/lhd when it reads the request
 *
 * @return: 0 = success, -1 = failure
 */
static struct crownlte_backoff bbd_reset_rl =
	CROWNLTE_BACKOFF_INIT(BBD_RESET_BURST, BBD_RESET_WINDOW_MS,
			      BBD_RESET_BACKOFF_MS, BBD_RESET_BACKOFF_MAX_MS);

int bbd_mcu_reset(bool IsNoResp)
{
	int ret;

	/* R15: process context only (works and lhd syscalls), never atomic */
	mutex_lock(&bbd.lk.reset_mutex);
	ret = bbd_mcu_reset_locked(IsNoResp, false, 0);
	mutex_unlock(&bbd.lk.reset_mutex);
	return ret;
}
EXPORT_SYMBOL(bbd_mcu_reset);

/*
 * retry: a deferred reset of reset epoch `epoch` (bbd_reset_retry_work());
 * it is dropped if the epoch changed. Every caller of the limiter (LHD
 * killer patch timeout, the ttyBCM worker's no-response, the SSP reset and
 * debug works via reset_mcu_gen()) gets the same deferral when refused.
 */
/* bbd.lk.reset_mutex held */
static int bbd_mcu_reset_locked(bool IsNoResp, bool retry, unsigned int epoch)
{
	unsigned long long left;
	unsigned int n = 0;
	bool engaged;

	/*
	 * crownlte S2: the kernel never loops hub resets fast. R13 F4: at most
	 * BBD_RESET_BURST kernel-initiated resets (LHD kill or RESET_REQ) per
	 * 5 min, then a backoff (1 min doubling up to 5 min), never a per-boot
	 * end. lhd has its own limit (lhd.conf LheMaxMcuResetTries) and the
	 * ACPM LDO37 policy rate-limits "on" requests the same way.
	 */
	if (bbd.dead)		/* R16: the hub stack was removed */
		return -ENODEV;
	if (retry && epoch != bbd.lk.reset_epoch) {
		pr_info("[SSPBBD] bbd: deferred hub reset dropped (hub restarted, recovered or session changed)\n");
		return 0;
	}
	left = crownlte_backoff_take(&bbd_reset_rl,
				     ktime_get_boottime_ns() / NSEC_PER_MSEC, &engaged);
	if (!left) {
		n = ++bbd.lk.kernel_resets;
	} else {
		/* R14 (Sol R13-S1): keep it pending, retry when the backoff ends */
		bbd.lk.reset_pending = true;
		bbd.lk.reset_pending_noresp = IsNoResp;
		bbd.lk.reset_pending_epoch = bbd.lk.reset_epoch;
	}
	if (engaged)
		pr_warn("[SSPBBD] bbd: more than %d hub resets in %d s: backing off for %llu s\n",
			BBD_RESET_BURST, BBD_RESET_WINDOW_MS / 1000, left / 1000);
	if (left) {
		if (bbd.lk.workq)
			mod_delayed_work(bbd.lk.workq, &bbd.lk.retry_work,
					 msecs_to_jiffies(left) + 1);
		pr_err_ratelimited("[SSPBBD] bbd: hub reset request deferred: backoff, retried in %llu s\n",
				   (left + 999) / 1000);
		return -EBUSY;
	}
	pr_info("[SSPBBD] bbd: reset request from sensor hub (#%u this boot, %s%s)\n",
		n, IsNoResp ? "no response" : "lhd timer", retry ? ", deferred" : "");

	if (bbd.ssp_cb && bbd.ssp_cb->on_mcu_reset)
		bbd.ssp_cb->on_mcu_reset(bbd.ssp_priv, IsNoResp);

	if (bbd.lk.enabled) {
		int ret;
		/* to fix lhd hang issue, we don't use lhd's control interface to reset mcu.  */
		/* R15: the epoch cannot change while reset_mutex is held */
		spin_lock(&bbd.lk.lock);
		if (bbd.lk.lhd == NULL || bbd.lk.resetting) {
			pr_err("[SSP] lhd is NULL or resetting");
			ret = -1;
		} else {
			bbd.lk.resetting = true;
			ret = kill_pid(bbd.lk.lhd, SIGKILL, 1);
		}
		spin_unlock(&bbd.lk.lock);
		return ret;
	} else
		return bbd_on_read(BBD_MINOR_CONTROL, BBD_CTRL_RESET_REQ, strlen(BBD_CTRL_RESET_REQ)+1);
}



//--------------------------------------------------------------
//
//			   BBD device struct
//
//--------------------------------------------------------------

/*
 * bbd_control - Handles command string from lhd
 *
 *
 */
/*
 * crownlte S2: lhd's debug switches. RNG/PZC debug make the kernel send
 * extra debug-mode SSI register reads, SSI/SSP/BBD debug dump traffic to
 * the log. None is needed by lhd; all ON requests are refused (logged).
 */
static const char * const bbd_refused_ctrl[] = {
	"BBD:DEBUG=1", "SSP:DEBUG=1", "SSI:DEBUG=1", "PZC:DEBUG=1",
	"RNG:DEBUG=1", "SSP:DEBUG_TIME=1",
};

/* integration-8 r1: lhd sends a command per GNSS/hub state change; the first 64 at info */
static struct crownlte_loglimit bbd_control_ll =
	CROWNLTE_LOGLIMIT_INIT("bbd_control commands", 64);

static ssize_t bbd_control(const char *buf, ssize_t len)
{
	int i;

	if (crownlte_loglimit(&bbd_control_ll))
		pr_info("%s : %s\n", __func__, buf);
	else
		pr_debug("%s : %s\n", __func__, buf);

	/*
	 * R16: the hub stack was removed. R17 (Sol R16-S4): only a fast path;
	 * every caller runs inside the teardown gate, which bbd_teardown()'s
	 * caller holds exclusively, so no command (PATCH_BEGIN: patch_wake_lock)
	 * can still be past this check when the teardown releases the wakelocks.
	 */
	if (READ_ONCE(bbd.dead)) {
		pr_err_ratelimited("[SSPBBD] bbd: control ignored: hub stack removed\n");
		return -ENODEV;
	}

	for (i = 0; i < ARRAY_SIZE(bbd_refused_ctrl); i++) {
		if (strstr(buf, bbd_refused_ctrl[i])) {
			pr_warn("[SSPBBD] bbd: control \"%s\" refused (S2: no debug switches from userspace)\n",
				bbd_refused_ctrl[i]);
			return len;
		}
	}

	if (strstr(buf, ESW_CTRL_READY)) {
		bbd_reset_retry_drop("hub ready");	/* R14: recovered */

		if (bbd.ssp_cb && bbd.ssp_cb->on_mcu_ready)
			bbd.ssp_cb->on_mcu_ready(bbd.ssp_priv, true);

		if (wake_lock_active(&bbd.patch_wake_lock))
			wake_unlock(&bbd.patch_wake_lock);
	} else if (strstr(buf, ESW_CTRL_NOTREADY)) {
		struct circ_buf *circ = &bbd.priv[BBD_MINOR_SENSOR].read_buf;

		circ->head = circ->tail = 0;
		if (bbd.ssp_cb && bbd.ssp_cb->on_mcu_ready)
			bbd.ssp_cb->on_mcu_ready(bbd.ssp_priv, false);

		if (wake_lock_active(&bbd.patch_wake_lock))
			wake_unlock(&bbd.patch_wake_lock);
	} else if (strstr(buf, ESW_CTRL_CRASHED)) {
		struct circ_buf *circ = &bbd.priv[BBD_MINOR_SENSOR].read_buf;

		circ->head = circ->tail = 0;

		if (bbd.ssp_cb && bbd.ssp_cb->on_mcu_ready)
			bbd.ssp_cb->on_mcu_ready(bbd.ssp_priv, false);

		if (bbd.ssp_cb && bbd.ssp_cb->on_control)
			bbd.ssp_cb->on_control(bbd.ssp_priv, buf);
	} else if (strstr(buf, BBD_CTRL_SSI_PATCH_BEGIN)) {
		wake_lock(&bbd.patch_wake_lock);
#if 0
	} else if (strstr(buf, BBD_CTRL_DEBUG_ON)) {
		bbd.db = true;
#endif
	} else if (strstr(buf, BBD_CTRL_DEBUG_OFF)) {
		bbd.db = false;
#ifdef CONFIG_BCM_GPS_SPI_DRIVER
	} else if (strstr(buf, SSI_DEBUG_OFF)) {
		ssi_dbg = false;
	} else if (strstr(buf, PZC_DEBUG_OFF)) {
		ssi_dbg_pzc = false;
	} else if (strstr(buf, RNG_DEBUG_OFF)) {
		ssi_dbg_rng = false;
#endif
#ifdef CONFIG_LHD_KILLER
	} else if (strstr(buf, BBD_CTRL_PASSTHRU_ON)) {
		pr_info("[SSPBBD] PatchTimer Start\n");
		/* Sol R8 S3: a new patch: the hub's transport starts again */
		crownlte_shub_s2_hub_restarted("patch download starts");	/* Sol R11 */
		bbd_enable_lk();
		bbd_dlw_open();
	} else if (strstr(buf, BBD_CTRL_PASSTHRU_OFF)) {
		pr_info("[SSPBBD] Patch Done Timer Off\n");
		bbd_disable_lk();
		bbd_reset_retry_drop("patch download finished");	/* R14 */
		bbd_dlw_close("BBD:PassThru=0");
#endif /* CONFIG_LHD_KILLER */
	} else if (bbd.ssp_cb && bbd.ssp_cb->on_control) {
		/* Tell SHMD about the unknown control string */
		bbd.ssp_cb->on_control(bbd.ssp_priv, buf);
	}

	return len;
}



//--------------------------------------------------------------
//
//			   BBD Common File Functions
//
//--------------------------------------------------------------

/*
 * bbd_common_open - Common open function for BBD devices
 *
 */
/*
 * R17 (Sol R16): every BBD entry point (the file operations and the
 * /sys/bbd stores) runs inside the hub-stack teardown gate (outermost
 * lock, crownlte_shub_s2.c) and only once bbd_init() completed
 * (bbd_ready, Sol R16-S3: a failed init unwinds with no node or store
 * ever admitted, so a retry may re-initialise its state).
 */
static bool bbd_ready;

static bool bbd_enter(void)
{
	if (!crownlte_shub_gate_enter())
		return false;
	if (smp_load_acquire(&bbd_ready))
		return true;
	crownlte_shub_gate_exit();
	return false;
}

static int bbd_common_open(struct inode *inode, struct file *filp)
{
	unsigned int minor = iminor(inode);
	struct circ_buf *circ = &bbd.priv[minor].read_buf;
	struct s2_session *sess;

	pr_info("%s++\n", __func__);

	if (minor >= BBD_DEVICE_INDEX)
		return -ENODEV;

	pr_info("%s", bbd.priv[minor].name);

	/* crownlte S2 (Sol R1 #3a): only the pinned vendor lhd; R4: per-file session */
	sess = crownlte_shub_s2_trusted_open(bbd.priv[minor].name);
	if (IS_ERR(sess))
		return PTR_ERR(sess);

	/*
	 * G3 / R13 F3: /dev/bbd_patch and /dev/bbd_sensor have no write
	 * operation (as on 4.9, a write fails with -EINVAL). lhd opens
	 * /dev/bbd_sensor O_RDWR, which 4.9 accepted, so the open mode is not
	 * checked; nothing can be written through either node all the same.
	 */

	mutex_lock(&bbd.priv[minor].lock);
	if (bbd.priv[minor].busy && minor != BBD_MINOR_CONTROL) {
		mutex_unlock(&bbd.priv[minor].lock);
		crownlte_shub_s2_trusted_close(sess);
		return -EBUSY;
	}
	bbd.priv[minor].busy = true;
	mutex_unlock(&bbd.priv[minor].lock);
	if (minor == BBD_MINOR_PATCH)
		bbd_dlw_patch_opened();

	/* Reset circ buffer */
	circ->head = circ->tail = 0;

	filp->private_data = sess;	/* Sol R4: the file's session */

	pr_info("%s--\n", __func__);
	if (minor == BBD_MINOR_SENSOR) {
		struct pid *pid = get_task_pid(current, PIDTYPE_TGID), *old;

		spin_lock(&bbd.lk.lock);
		old = bbd.lk.lhd;
		bbd.lk.lhd = pid;
		bbd.lk.resetting = false;
		spin_unlock(&bbd.lk.lock);
		put_pid(old);
	}
	crownlte_shub_s2_open_done(sess);	/* Sol R14-S4 */
	return 0;
}

/*
 * bbd_common_release - Common release function for BBD devices
 */
static int bbd_common_release(struct inode *inode, struct file *filp)
{
	unsigned int minor = iminor(inode);

	BUG_ON(minor >= BBD_DEVICE_INDEX);

	pr_info("%s[%s]++\n", __func__, bbd.priv[minor].name);
	/* Sol R4: a stale file (retired session) touches nothing of the current one */
	if (crownlte_shub_s2_close_begin(filp->private_data)) {
		bbd.priv[minor].busy = false;
		if (minor == BBD_MINOR_SENSOR) {
			struct pid *old;

			spin_lock(&bbd.lk.lock);
			old = bbd.lk.lhd;
			bbd.lk.lhd = NULL;
			spin_unlock(&bbd.lk.lock);
			put_pid(old);
		}
	}
	crownlte_shub_s2_close_end(filp->private_data);
	pr_info("%s[%s]--\n", __func__, bbd.priv[minor].name);
	return 0;
}

/*
 * bbd_common_read - Common read function for BBD devices
 *
 * lhd reads from BBD devices via this function
 *
 */
static ssize_t bbd_common_read(struct file *filp, char __user *buf, size_t size, loff_t *ppos)
{
	unsigned int minor = iminor(file_inode(filp));
	//struct bbd_device *bbd = filp->private_data;
	struct circ_buf *circ = &bbd.priv[minor].read_buf;
	size_t rd_size = 0;

	BUG_ON(minor >= BBD_DEVICE_INDEX);
	/* Sol R2 #4: only the lhd that opened the hub nodes, untraced */
	if (crownlte_shub_s2_trusted_io(filp->private_data, bbd.priv[minor].name))
		return -EPERM;
	//pr_info("%s[%s]++\n", __func__, bbd.priv[minor].name);

	mutex_lock(&bbd.priv[minor].lock);

	/* Copy from circ buffer to lhd
	 * Because lhd's buffer is linear, we may require 2 copies from [tail..end] and [end..head]
	 */
	do {
		size_t cnt_to_end = CIRC_CNT_TO_END(circ->head, circ->tail, BBD_BUFF_SIZE);
		size_t copied = min(cnt_to_end, size);

		WARN_ON(copy_to_user(buf + rd_size, (void *) circ->buf + circ->tail, copied));
		size -= copied;
		rd_size += copied;
		circ->tail = (circ->tail + copied) & (BBD_BUFF_SIZE - 1);

	} while (size > 0 && CIRC_CNT(circ->head, circ->tail, BBD_BUFF_SIZE));

	mutex_unlock(&bbd.priv[minor].lock);

	bbd_log_hex(bbd_dev_name[minor], buf, rd_size);

#ifdef DEBUG_1HZ_STAT
	bbd_update_stat(STAT_RX_LHD, rd_size);
#endif
	//pr_info("%s[%s]--\n", __func__, bbd.priv[minor].name);
	return rd_size;
}

/*
 * bbd_common_write - Common write function for BBD devices *
 * lhd writes to BBD devices via this function
 *
 */
static ssize_t bbd_common_write(struct file *filp, const char __user *buf, size_t size, loff_t *ppos)
{
	unsigned int minor = iminor(file_inode(filp));
	//struct bbd_device *bbd = filp->private_data;

	//BUG_ON(size >= BBD_BUFF_SIZE);
	if (size >= BBD_BUFF_SIZE)
		return -EINVAL;

	if (copy_from_user(bbd.priv[minor].write_buf, buf, size))
		return -EFAULT;
	bbd.priv[minor].write_buf[size] = 0;	/* control strings are parsed */

#ifdef DEBUG_1HZ_STAT
	bbd_update_stat(STAT_TX_LHD, size);
#endif
	return size;
}

/*
 * bbd_common_poll - Common poll function for BBD devices
 *
 */
static unsigned int bbd_common_poll(struct file *filp, poll_table *wait)
{
	unsigned int minor = iminor(file_inode(filp));
	//struct bbd_device *bbd = filp->private_data;
	struct circ_buf *circ = &bbd.priv[minor].read_buf;
	unsigned int mask = 0;

	BUG_ON(minor >= BBD_DEVICE_INDEX);

	/*
	 * Sol R7 #2: register first, then check the session, so a retirement
	 * (which wakes this queue after marking the session) is never missed
	 */
	poll_wait(filp, &bbd.priv[minor].poll_wait, wait);

	/* Sol R4: a stale file of a retired session only reports an error */
	if (!crownlte_shub_s2_session_current(filp->private_data))
		return POLLERR;

	if (CIRC_CNT(circ->head, circ->tail, BBD_BUFF_SIZE))
		mask |= POLLIN;

	return mask;
}




//--------------------------------------------------------------
//
//			   BBD Device Specific File Functions
//
//--------------------------------------------------------------

/*
 * bbd_sensor_write - BBD's RPC calls this function to send sensor packet
 *
 * @buf: contains sensor packet coming from gpsd/lhd
 *
 */
static unsigned long init_time = 0;
static unsigned long clock_get_ms(void)
{
	unsigned long now = (unsigned long)ktime_to_ms(ktime_get_real());

	if (init_time == 0)
		init_time = now;

	return now - init_time;
}

static ktime_t bbd_sensor_time;
ssize_t bbd_sensor_write(const char *buf, size_t size)
{
	unsigned long start_time = 0, end_time = 0, delta = 0;

	start_time = clock_get_ms();

	bbd_sensor_time = ktime_get_boottime();
	/* Copies into /dev/bbd_shmd. If SHMD was sleeping in poll_wait, bbd_on_read() wakes it up also */

#ifdef DEBUG_1HZ_STAT
	bbd_update_stat(STAT_RX_SSP, size);
#endif
	/* OK. Now call pre-registered SHMD callbacks */
	if (bbd.ssp_cb->on_packet)
		bbd.ssp_cb->on_packet(bbd.ssp_priv, buf, size);
	else if (bbd.ssp_cb->on_packet_alarm) {
		bbd_on_read(BBD_MINOR_SHMD, buf, size);
		bbd.ssp_cb->on_packet_alarm(bbd.ssp_priv);
	} else
		pr_err("%s no SSP on_packet callback registered. Dropped %u bytes\n", __func__, (unsigned int)size);

	end_time = clock_get_ms();
	delta = end_time - start_time;
	
	if (delta > 100)
		pr_err("[SSPBBD] SSP consumed %lu msec in handling %u bytes sensor data", delta, (int)size);

	return size;
}

s64 get_sensor_time_delta_us(void)
{
	return ktime_us_delta(ktime_get_boottime(), bbd_sensor_time);
}


/*
 * bbd_control_write - Write function for BBD control (/dev/bbd_control)
 *
 *  Receives control string from lhd and handles it
 *
 */
static ssize_t bbd_control_write(struct file *filp, const char __user *buf, size_t size, loff_t *ppos)
{
	unsigned int minor = iminor(file_inode(filp));
	//struct bbd_device *bbd = filp->private_data;

	if (crownlte_shub_s2_trusted_io(filp->private_data, "bbd_control"))
		return -EPERM;

	/* get command string first */
	ssize_t len = bbd_common_write(filp, buf, size, ppos);

	if (len <= 0)
		return len;

	/* Process received command string */
	return bbd_control(bbd.priv[minor].write_buf, len);
}

static ssize_t bbd_patch_read(struct file *filp, char __user *buf, size_t size, loff_t *ppos)
{
	ssize_t rd_size = size;
	size_t  offset = filp->f_pos;

	if (!bbd.patch_ok)	/* G2: never reached, the node is not created */
		return -EPERM;
	if (crownlte_shub_s2_trusted_io(filp->private_data, "bbd_patch"))
		return -EPERM;

	if (offset >= sizeof(bbd_patch)) {	   /* signal EOF */
		*ppos = 0;
		return 0;
	}
	if (offset+size > sizeof(bbd_patch))
		rd_size = sizeof(bbd_patch) - offset;
	if (copy_to_user(buf, bbd_patch + offset, rd_size))
		rd_size = -EFAULT;
	else
		*ppos = filp->f_pos + rd_size;

	return rd_size;
}

/*
 * Sol R5 #5: always readable for its session; POLLERR for a stale descriptor.
 * Sol R6 #2: registers on the patch node's queue first, so a waiter
 * (EPOLLET too) is woken by bbd_session_retired(), which wakes every node's
 * queue after the session was marked retired or ended.
 */
static unsigned int bbd_patch_poll(struct file *filp, poll_table *wait)
{
	poll_wait(filp, &bbd.priv[BBD_MINOR_PATCH].poll_wait, wait);
	if (!crownlte_shub_s2_session_current(filp->private_data))
		return POLLERR;
	return POLLIN | POLLRDNORM;
}


//--------------------------------------------------------------
//
//			   Sysfs
//
//--------------------------------------------------------------
static ssize_t store_sysfs_bbd_control(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t len)
{
	struct s2_session *hold;

	if (!bbd_enter())	/* R17 (Sol R16-S4) */
		return -ENODEV;
	/* Sol R2 #4: control strings only from the authorised lhd */
	/* Sol R5 #4: held like an open file, so no final cleanup runs under it */
	hold = crownlte_shub_s2_io_hold("/sys/bbd/bbd");
	if (hold) {
		bbd_control(buf, strnlen(buf, len) + 1);
		crownlte_shub_s2_trusted_close(hold);
	}
	crownlte_shub_gate_exit();
	return hold ? len : -EPERM;
}

static ssize_t show_sysfs_bbd_pl(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
#if 0
		const struct stTransportLayerStats *p = 0;

		p = TransportLayer_GetStats(&bbd.engine.bridge.m_otTL);
		if (!p)
			return 0;

	return sprintf(buf,
					"RxGarbageBytes=%lu\n"
					"RxPacketLost=%lu\n"
					"RemotePacketLost=%lu\n"
					"RemoteGarbage=%lu\n"
					"PacketSent=%lu\n"
					"PacketReceived=%lu\n"
					"AckReceived=%lu\n"
					"ReliablePacketSent=%lu\n"
					"ReliableRetransmit=%lu\n"
					"ReliablePacketReceived=%lu\n"
					"MaxRetransmitCount=%lu\n",
			p->ulRxGarbageBytes,
			p->ulRxPacketLost,
			p->ulRemotePacketLost, /* approximate */
			p->ulRemoteGarbage, /* approximate */
			p->ulPacketSent,		 /* number of normal packets sent */
			p->ulPacketReceived,
			p->ulAckReceived,
			p->ulReliablePacketSent,
			p->ulReliableRetransmit,
			p->ulReliablePacketReceived,
			p->ulMaxRetransmitCount);
#endif
	return 0;
}

static ssize_t store_sysfs_lk_timeout(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t len)
{
	struct s2_session *hold;
	int status;

	if (!bbd_enter())	/* R17 */
		return -ENODEV;
	hold = crownlte_shub_s2_io_hold("/sys/bbd/lk_timeout");
	if (!hold) {
		crownlte_shub_gate_exit();
		return -EPERM;
	}
	status = kstrtol(buf, 0, &bbd.lk.timeout_sec);

	if (bbd.lk.timeout_sec < 10)
		bbd.lk.timeout_sec = 10; //base timeout 10sec
	crownlte_shub_s2_trusted_close(hold);
	crownlte_shub_gate_exit();
	return status ? : len;
}
static ssize_t show_sysfs_lk_timeout(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return sprintf(buf, "timeout for lhd killer : %ld sec\n", bbd.lk.timeout_sec);
}
static ssize_t store_sysfs_lk_enable(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t len)
{
	struct s2_session *hold;

	if (!bbd_enter())	/* R17 */
		return -ENODEV;
	hold = crownlte_shub_s2_io_hold("/sys/bbd/lk_enable");
	if (!hold) {
		crownlte_shub_gate_exit();
		return -EPERM;
	}
	if (len)
		bbd.lk.enabled = buf[0] == '0' ? false : true;
	crownlte_shub_s2_trusted_close(hold);
	crownlte_shub_gate_exit();

	return len;
}
static ssize_t show_sysfs_lk_enable(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return sprintf(buf, "lhd killer %s\n", bbd.lk.enabled ? "enabled" : "disabled");
}

static struct kobj_attribute bbd_attr_bbd =
	__ATTR(bbd, 0220, NULL, store_sysfs_bbd_control);
static struct kobj_attribute bbd_attr_pl =
	__ATTR(pl, 0440, show_sysfs_bbd_pl, NULL);
static struct kobj_attribute bbd_attr_lk_timeout =
	__ATTR(lk_timeout, 0660, show_sysfs_lk_timeout, store_sysfs_lk_timeout);
static struct kobj_attribute bbd_attr_lk_enable =
	__ATTR(lk_enable, 0660, show_sysfs_lk_enable, store_sysfs_lk_enable);

static struct attribute *bbd_attributes[] = {
	&bbd_attr_bbd.attr,
	&bbd_attr_pl.attr,
	&bbd_attr_lk_timeout.attr,
	&bbd_attr_lk_enable.attr,
	NULL
};

static const struct attribute_group bbd_group = {
	.attrs = bbd_attributes,
};


//--------------------------------------------------------------
//
//			   Misc Functions
//
//--------------------------------------------------------------
void bbd_log_hex(const char *pIntroduction,
		const unsigned char *pData,
		unsigned long ulDataLen)
{
	const unsigned char *pDataEnd = pData + ulDataLen;

	if (likely(!bbd.db))
		return;
	if (!pIntroduction)
		pIntroduction = "...unknown...";

	while (pData < pDataEnd) {
		char buf[128];
		size_t bufsize = sizeof(buf) - 3;
		size_t lineLen = pDataEnd - pData;
		size_t perLineCount = lineLen;

		if (lineLen > 32) {
			lineLen = 32;
			perLineCount = lineLen;
		}

		snprintf(buf, bufsize, "%s [%u] { ", pIntroduction,
				(unsigned int)lineLen);

		for (; perLineCount > 0; ++pData, --perLineCount) {
			size_t len = strlen(buf);

			snprintf(buf+len, bufsize - len, "%02X ", *pData);
		}
		pr_info("%s}\n", buf);
	}
}

/*
 *
 * bbd_on_read - Push data into read buffer of specified char device.
 *   if minor is bbd_sensor
 *
 * @buf: linear buffer
 */
ssize_t bbd_on_read(unsigned int minor, const unsigned char *buf, size_t size)
{
	struct circ_buf *circ = &bbd.priv[minor].read_buf;
	size_t wr_size = 0;

	bbd_log_hex(bbd_dev_name[minor], buf, size);

	mutex_lock(&bbd.priv[minor].lock);

	/* If there's not enough speace, drop it but try waking up reader */
	if (CIRC_SPACE(circ->head, circ->tail, BBD_BUFF_SIZE) < size) {
		pr_err("%s read buffer full. Dropping %u bytes\n",
				bbd_dev_name[minor], (unsigned int)size);
		goto skip;
	}

	/* Copy into circ buffer from linear buffer
	 * We may require 2 copies from [head..end] and [start..head]
	 */
	do {
		size_t space_to_end = CIRC_SPACE_TO_END(circ->head, circ->tail, BBD_BUFF_SIZE);
		size_t copied = min(space_to_end, size);

		memcpy((void *) circ->buf + circ->head, buf + wr_size, copied);
		size -= copied;
		wr_size += copied;
		circ->head = (circ->head + copied) & (BBD_BUFF_SIZE - 1);

	} while (size > 0 && CIRC_SPACE(circ->head, circ->tail, BBD_BUFF_SIZE));
skip:
	mutex_unlock(&bbd.priv[minor].lock);

	/* Wake up reader */
	wake_up(&bbd.priv[minor].poll_wait);


	return wr_size;
}

ssize_t bbd_request_mcu(bool on)
{
	pr_info("%s(%s) called", __func__, (on) ? "On" : "Off");
	if (on)
		return bbd_on_read(BBD_MINOR_CONTROL, GPSD_SENSOR_ON, strlen(GPSD_SENSOR_ON) + 1);

	bbd.ssp_cb->on_mcu_ready(bbd.ssp_priv, false);
	return bbd_on_read(BBD_MINOR_CONTROL, GPSD_SENSOR_OFF, strlen(GPSD_SENSOR_OFF) + 1);
}
EXPORT_SYMBOL(bbd_request_mcu);

//--------------------------------------------------------------
//
//			   PM operation
//
//--------------------------------------------------------------
static int bbd_suspend(pm_message_t state)
{
	pr_info("[SSPBBD]: %s ++\n", __func__);

#ifdef DEBUG_1HZ_STAT
	bbd_disable_stat();
#endif
#ifdef CONFIG_SENSORS_SSP
	/* Call SSP suspend */
	if (bbd.ssp_priv)
		ssp_bbd_suspend(bbd.ssp_priv);
#endif
	mdelay(20);

	pr_info("[SSPBBD]: %s --\n", __func__);
	return 0;
}

static int bbd_resume(void)
{
#ifdef CONFIG_SENSORS_SSP
	/* Call SSP resume */
	if (bbd.ssp_priv)
		ssp_bbd_resume(bbd.ssp_priv);
#endif
#ifdef DEBUG_1HZ_STAT
	bbd_enable_stat();
#endif
	wake_lock_timeout(&bbd.bbd_wake_lock, HZ/2);

	return 0;
}

static int bbd_notifier(struct notifier_block *nb, unsigned long event, void *data)
{
	pm_message_t state = {0};

	switch (event) {
	case PM_SUSPEND_PREPARE:
		pr_info("%s going to sleep", __func__);
		state.event = event;
		bbd_suspend(state);
		break;
	case PM_POST_SUSPEND:
		pr_info("%s waking up", __func__);
		bbd_resume();
		break;
	}
	return NOTIFY_OK;
}

static struct notifier_block bbd_notifier_block = {
	.notifier_call = bbd_notifier,
};

//--------------------------------------------------------------
//
//			   BBD Device Init and Exit
//
//--------------------------------------------------------------


/*
 * R17 (Sol R16-S1/S4): the BBD file operations inside the teardown gate
 * (bbd_enter()); a release is always admitted (crownlte_shub_gate_hold()),
 * a stale file's release touches nothing of a retired session.
 */
static int bbd_gated_open(struct inode *inode, struct file *filp)
{
	int ret;

	if (!bbd_enter())
		return -ENODEV;
	ret = bbd_common_open(inode, filp);
	crownlte_shub_gate_exit();
	return ret;
}

static int bbd_gated_release(struct inode *inode, struct file *filp)
{
	int ret;

	crownlte_shub_gate_hold();
	ret = bbd_common_release(inode, filp);
	crownlte_shub_gate_exit();
	return ret;
}

static ssize_t bbd_gated_read(struct file *filp, char __user *buf, size_t size, loff_t *ppos)
{
	ssize_t ret;

	if (!bbd_enter())
		return -ENODEV;
	ret = bbd_common_read(filp, buf, size, ppos);
	crownlte_shub_gate_exit();
	return ret;
}

static unsigned int bbd_gated_poll(struct file *filp, poll_table *wait)
{
	unsigned int mask;

	if (!bbd_enter())
		return POLLERR;
	mask = bbd_common_poll(filp, wait);
	crownlte_shub_gate_exit();
	return mask;
}

static ssize_t bbd_gated_control_write(struct file *filp, const char __user *buf, size_t size, loff_t *ppos)
{
	ssize_t ret;

	if (!bbd_enter())
		return -ENODEV;
	ret = bbd_control_write(filp, buf, size, ppos);
	crownlte_shub_gate_exit();
	return ret;
}

static ssize_t bbd_gated_patch_read(struct file *filp, char __user *buf, size_t size, loff_t *ppos)
{
	ssize_t ret;

	if (!bbd_enter())
		return -ENODEV;
	ret = bbd_patch_read(filp, buf, size, ppos);
	crownlte_shub_gate_exit();
	return ret;
}

static unsigned int bbd_gated_patch_poll(struct file *filp, poll_table *wait)
{
	unsigned int mask;

	if (!bbd_enter())
		return POLLERR;
	mask = bbd_patch_poll(filp, wait);
	crownlte_shub_gate_exit();
	return mask;
}

static const struct file_operations bbd_fops[BBD_DEVICE_INDEX] = {
	/* bbd shmd file operations */
	{
		.owner		  =  THIS_MODULE,
	},
	/* bbd sensor file operations */
	{
		.owner		=  THIS_MODULE,
		.open		=  bbd_gated_open,
		.release	=  bbd_gated_release,
		.read		=  bbd_gated_read,
		.write		=  NULL,
		.poll		=  bbd_gated_poll,
	},
	/* bbd control file operations */
	{
		.owner		=  THIS_MODULE,
		.open		=  bbd_gated_open,
		.release	=  bbd_gated_release,
		.read		=  bbd_gated_read,
		.write		=  bbd_gated_control_write,
		.poll		=  bbd_gated_poll,
	},
	/* bbd patch file operations */
	{
		.owner		=  THIS_MODULE,
		.open		=  bbd_gated_open,
		.release	=  bbd_gated_release,
		.read		=  bbd_gated_patch_read,
		.write		=  NULL, /* /dev/bbd_patch is read-only */
		.poll		=  bbd_gated_patch_poll,	/* Sol R5 #5 */
	},
};


/*
 * crownlte S2 hard guard G2: the compiled-in RAM patch must be exactly the
 * one 4.9 serves (bbd_patch_file_crown.h; 851,283 bytes with the NUL,
 * sha256 5568dff0...0537) and its header must name the BCM47752 ROM, the
 * sensor hub application and the RAM patch address. Otherwise
 * /dev/bbd_patch is not created and lhd has no patch (sensors stay off).
 */
static bool bbd_patch_check(void)
{
	static const char * const fields[] = {
		"<AsicVersion=0x004775B0>", "<Name=bcm_sensorhub_a1>",
		"<PatchAddress=0x00800161>", "<Type=Application>",
	};
	u8 digest[SHA256_DIGEST_SIZE];
	char hex[2 * SHA256_DIGEST_SIZE + 1];
	size_t hdr = min_t(size_t, sizeof(bbd_patch), 1024);
	int i;

	sha256(bbd_patch, sizeof(bbd_patch), digest);
	bin2hex(hex, digest, sizeof(digest));
	hex[sizeof(hex) - 1] = 0;
	if (sizeof(bbd_patch) != BBD_PATCH_SIZE || strcmp(hex, BBD_PATCH_SHA256)) {
		pr_err("[SSPBBD] bbd: patch hash mismatch (%zu bytes, sha256 %s), refusing: no /dev/bbd_patch\n",
		       sizeof(bbd_patch), hex);
		return false;
	}
	for (i = 0; i < ARRAY_SIZE(fields); i++) {
		if (!strnstr((const char *)bbd_patch, fields[i], hdr)) {
			pr_err("[SSPBBD] bbd: patch header lacks %s, refusing: no /dev/bbd_patch\n",
			       fields[i]);
			return false;
		}
	}
	pr_info("[SSPBBD] bbd: patch sha256 ok (%s, %zu bytes; AsicVersion 0x004775B0, bcm_sensorhub_a1 at 0x00800161, RAM only)\n",
		hex, sizeof(bbd_patch));
	return true;
}

/*
 * R16 (Sol R15-S1): bbd_init() ran (its state, works and timers exist from
 * then on). A second probe must not memset or re-initialise them.
 * R17 (Sol R16-S3): cleared again when bbd_init() fails (bbd_init_unwind()):
 * that probe may be retried. Set for good by a success.
 */
static bool bbd_probed;

/*
 * R16 (Sol R15-S1): terminal BBD/SSP teardown, on ttyBCM removal (after the
 * hub session was retired and the RX side stopped). R17 (Sol R16): the
 * caller holds the teardown gate exclusively, so no file operation or
 * store is in progress (or will be admitted) any more. Producers first:
 * dead is set under bbd.lk.reset_mutex (no reset, no retry scheduling) and
 * before the timer shutdown (no LHD-killer work queueing after the drain;
 * R17: timer_shutdown_sync(), so nothing can re-arm it); the PM notifier
 * (which re-arms the SSP debug timer) is removed. Then every BBD and SSP
 * timer and work is cancelled synchronously, the retry work outside
 * reset_mutex (it takes it), the BBD workqueue is destroyed and (R17, Sol
 * R16-S4) the BBD wakelocks are released. A later probe refuses to
 * re-initialise (bbd_probed); the hub stays down until reboot.
 */
void bbd_teardown(const char *why)
{
	if (!bbd_probed || bbd.dead)
		return;
	mutex_lock(&bbd.lk.reset_mutex);
	WRITE_ONCE(bbd.dead, true);
	bbd.lk.reset_pending = false;
	mutex_unlock(&bbd.lk.reset_mutex);

	if (bbd.pm_registered) {
		unregister_pm_notifier(&bbd_notifier_block);
		bbd.pm_registered = false;
	}
#ifdef CONFIG_LHD_KILLER
	timer_shutdown_sync(&bbd.lk.timer);	/* R17: a later mod_timer() is a no-op */
	bbd.lk.timer_enabled = false;
	cancel_work_sync(&bbd.lk.work);
	cancel_delayed_work_sync(&bbd.lk.retry_work);	/* outside reset_mutex */
	if (bbd.lk.workq) {
		destroy_workqueue(bbd.lk.workq);
		bbd.lk.workq = NULL;
	}
#endif
#ifdef DEBUG_1HZ_STAT
	bbd_exit_stat();
#endif
	if (bbd.ssp_priv)
		ssp_bbd_teardown(bbd.ssp_priv);
	/*
	 * R17 (Sol R16-S4): every control command that could take them has
	 * returned (gate) and none can run again: release the BBD wakelocks
	 * (patch_wake_lock: a download in progress; bbd_wake_lock: the resume
	 * timeout). The SSP ones are released by the code that takes them or
	 * time out (ssp_bbd_teardown()).
	 */
	wake_unlock(&bbd.patch_wake_lock);
	wake_unlock(&bbd.bbd_wake_lock);
	pr_info("[SSPBBD] bbd: torn down (%s): BBD/SSP works and timers stopped, wakelocks released, the hub stays down until reboot\n",
		why);
}

/*
 * R17 (Sol R16-S3): bbd_init() failed. It fails only before the PM notifier
 * and the SSP exist, the LHD killer was never armed (control commands are
 * refused until bbd_ready) and no node or store was ever admitted
 * (bbd_ready is false; the char devices are cdev_alloc()ed, so a lookup
 * still in flight holds its own cdev, not our state). Undo what is left
 * and make the probe retryable.
 */
static void bbd_init_unwind(void)
{
#ifdef CONFIG_LHD_KILLER
	if (bbd.lk.workq) {
		destroy_workqueue(bbd.lk.workq);
		bbd.lk.workq = NULL;
	}
#endif
	wake_lock_destroy(&bbd.patch_wake_lock);
	wake_lock_destroy(&bbd.bbd_wake_lock);
	kvfree(bbd_blob);
	bbd_blob = NULL;
	bbd_blob_len = 0;
	bbd_probed = false;
}

int bbd_init(struct device *dev)
{
	int minor, ret = -ENOMEM;
	ktime_t start = ktime_get_boottime();

	/*
	 * R16 (Sol R15-S1): never memset or re-initialise state whose works or
	 * timers may still be live; after a removal the hub stack needs a reboot.
	 * R17 (Sol R16-S3): after a failed (unwound) bbd_init() it may run again.
	 */
	if (bbd_probed) {
		pr_err("[SSPBBD] bbd: second probe refused: BBD/SSP were already initialised (removal is terminal until reboot)\n");
		return -EBUSY;
	}
	bbd_probed = true;

	/* Initialize BBD device */
	memset(&bbd, 0, sizeof(bbd));
	wake_lock_init(&bbd.bbd_wake_lock, WAKE_LOCK_SUSPEND, "bbd_wake_lock");
	wake_lock_init(&bbd.patch_wake_lock, WAKE_LOCK_SUSPEND, "patch_wake_lock");

#ifdef CONFIG_LHD_KILLER
	/* before any char device exists: open() of bbd_sensor uses lk.lock */
	bbd_init_lk();
	if (!bbd.lk.workq) {	/* R17: the timer callback queues onto it */
		pr_err("BBD:%s() no LHD-killer workqueue\n", __func__);
		goto exit;
	}
#endif
	bbd.patch_ok = bbd_patch_check();
	if (bbd.patch_ok)
		bbd_blob_decode();
	bbd_patch_enforce = of_property_read_bool(dev->of_node, "samsung,shub-patch-enforce");
	bbd_tl_filter_enforce = of_property_read_bool(dev->of_node, "samsung,shub-tx-enforce");
	pr_info("[SSPBBD] bbd: ttyBCM TX content rules: %s\n",
		bbd_tl_filter_enforce ? "enforce (DT samsung,shub-tx-enforce)" :
		"audit: forward, count, log each new rpc id once (framing and bounds always enforced)");
	pr_info("[SSPBBD] bbd: patch download content check: %s\n",
		bbd_patch_enforce ? "enforce (data must continue the pinned blob)" :
				    "measure-only (DT samsung,shub-patch-enforce absent)");

	/* Create class which is required for device_create() */
	bbd.class = class_create("bbd");
	if (IS_ERR(bbd.class)) {
		ret = PTR_ERR(bbd.class);
		pr_err("BBD:%s() failed to create class \"bbd\": %d\n", __func__, ret);
		goto exit;
	}

	ret = alloc_chrdev_region(&bbd.devt, 0, BBD_DEVICE_INDEX, "bbd");
	if (ret) {
		pr_err("BBD:%s() alloc_chrdev_region failed %d\n", __func__, ret);
		goto free_class;
	}

	/* Create BBD char devices */
	for (minor = 0; minor < BBD_DEVICE_INDEX; minor++) {
		dev_t devno = MKDEV(MAJOR(bbd.devt), minor);
		struct cdev *cdev;
		const char *name = bbd_dev_name[minor];
		struct device *cdevice;

		/* Init buf, waitqueue, mutex, etc. */
		bbd.priv[minor].name = bbd_dev_name[minor];
		bbd.priv[minor].read_buf.buf = bbd.priv[minor]._read_buf;

		init_waitqueue_head(&bbd.priv[minor].poll_wait);
		mutex_init(&bbd.priv[minor].lock);

		/* Don't register /dev/bbd_shmd */
		if (minor == BBD_MINOR_SHMD)
			continue;
		/* G2: no patch node unless the patch matches its pin */
		if (minor == BBD_MINOR_PATCH && !bbd.patch_ok)
			continue;

		/*
		 * Register cdev which relates above device number with this BBD
		 * device. R17 (Sol R16-S3): allocated, not embedded in bbd, so a
		 * char device lookup still holding it after a failed init never
		 * points into state a retry memsets (the file operations find
		 * their state by minor).
		 */
		cdev = cdev_alloc();
		if (!cdev) {
			ret = -ENOMEM;
			goto free_devs;
		}
		cdev->ops = &bbd_fops[minor];
		cdev->owner = THIS_MODULE;
		ret = cdev_add(cdev, devno, 1);
		if (ret) {
			pr_err("BBD:%s()) failed to cdev_add() \"%s\", ret=%d",
							__func__, name, ret);
			kobject_put(&cdev->kobj);
			goto free_devs;
		}
		bbd.priv[minor].dev = cdev;

		/* Let it show in FS */
		cdevice = device_create(bbd.class, NULL, devno, NULL, "%s", name);
		if (IS_ERR(cdevice)) {
			ret = PTR_ERR(cdevice);
			pr_err("BBD:%s() failed to device_create() \"%s\", ret=%d", __func__, name, ret);
			cdev_del(cdev);
			bbd.priv[minor].dev = NULL;
			goto free_devs;
		}

		/* Done. Put success log and init BBD specific fields */
		pr_info("BBD:%s(%d,%d) registered /dev/%s\n",
				  __func__, MAJOR(bbd.devt), minor, name);

	}

	/* Register sysfs entry */
	bbd.kobj = kobject_create_and_add("bbd", NULL);
	if (!bbd.kobj) {
		ret = -ENOMEM;
		goto free_devs;
	}
	ret = sysfs_create_group(bbd.kobj, &bbd_group);
	if (ret < 0) {
		pr_err("%s failed to sysfs_create_group \"bbd\", ret = %d",
							__func__, ret);
		goto free_kobj;
	}


	/* Register PM */
	ret = register_pm_notifier(&bbd_notifier_block);
	if (ret)
		pr_err("[SSPBBD] bbd: PM notifier not registered: %d\n", ret);
	else
		bbd.pm_registered = true;

#ifdef CONFIG_SENSORS_SSP
	/* Now, we can initialize SSP (direct call, no fake spi_device) */
	ssp_bbd_probe(to_spi_device(dev));
#endif
	pr_info("BBD:%s %lld nsec elapsed\n", __func__,
		ktime_to_ns(ktime_sub(ktime_get_boottime(), start)));

#ifdef DEBUG_1HZ_STAT
	bbd_init_stat();
#endif
	/* R17 (Sol R16-S3): from now on the nodes and stores admit callers */
	smp_store_release(&bbd_ready, true);
	return 0;

free_kobj:
	kobject_put(bbd.kobj);	/* waits for a store in progress (refused: !bbd_ready) */
free_devs:
	while (--minor > BBD_MINOR_SHMD) {
		dev_t devno = MKDEV(MAJOR(bbd.devt), minor);

		if (!bbd.priv[minor].dev)
			continue;
		device_destroy(bbd.class, devno);
		cdev_del(bbd.priv[minor].dev);
		bbd.priv[minor].dev = NULL;
	}
	unregister_chrdev_region(bbd.devt, BBD_DEVICE_INDEX);
free_class:
	class_destroy(bbd.class);
exit:
	bbd_init_unwind();	/* R17 (Sol R16-S3): retryable, the error propagates */
	return ret;
}

MODULE_AUTHOR("Broadcom");
MODULE_LICENSE("Dual BSD/GPL");

