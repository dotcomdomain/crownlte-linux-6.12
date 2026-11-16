/*
 * Copyright (c) 2013-2018 TRUSTONIC LIMITED
 * All Rights Reserved.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 */

#include <linux/workqueue.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/device.h>
#include <linux/debugfs.h>
#include <linux/version.h>

#include "main.h"
#include "fastcall.h"
#include "logging.h"
#include "platform.h"
#include "logging_reader.h"
#include <linux/crownlte-tee-r1.h>
#include "r1_stop.h"

/* Default length of the log ring buffer 256KiB */
#define LOG_BUF_ORDER			6

/* Max Len of a log line for printing */
#define LOG_LINE_SIZE			256

/* Definitions for log version 2 */
#define LOG_TYPE_MASK			(0x0007)
#define LOG_TYPE_CHAR			0
#define LOG_TYPE_INTEGER		1

/* Field length */
#define LOG_LENGTH_MASK			(0x00F8)
#define LOG_LENGTH_SHIFT		3

/* Extra attributes */
#define LOG_EOL				(0x0100)
#define LOG_INTEGER_DECIMAL		(0x0200)
#define LOG_INTEGER_SIGNED		(0x0400)

/* active cpu id */
#define LOG_CPUID_MASK            (0xF000)
#define LOG_CPUID_SHIFT           12

/* struct mc_logmsg, struct mc_trace_buf: logging_reader.h */

static struct logging_ctx {
	struct work_struct work;
	union {
		struct mc_trace_buf *trace_buf;	/* Circular log buffer */
		unsigned long trace_page;
	};
	bool	buffer_is_shared;	/* Log buffer cannot be freed */
	u32	tail;			/* MobiCore log read position */
	int	thread_err;
	u16	prev_source;		/* Previous Log source */
	char	line[LOG_LINE_SIZE + 1];/* Log Line buffer */
	u32	line_len;		/* Log Line buffer current length */
#if KERNEL_VERSION(4, 4, 0) > LINUX_VERSION_CODE
	u32	enabled;		/* Log can be disabled via debugfs */
#else
	bool	enabled;		/* Log can be disabled via debugfs */
#endif
	bool	dead;
	bool	cut;			/* line ended by the line buffer, not the SWd */
	struct mc_r1_scan r1scan;	/* TEE R1 STOP patterns (r1_stop.h) */
} log_ctx;

static inline void log_eol(u16 source, u32 cpuid)
{
	int r1_hit;

	if (!log_ctx.line_len)
		return;

	/*
	 * crownlte TEE R1: fatal SWd RPMB lines latch the sticky STOP, before
	 * the line is printed (Sol R3-S3): console output or preemption must
	 * not delay the latch while another CPU passes the open checks.
	 */
	r1_hit = mc_r1_stop_scan(&log_ctx.r1scan, log_ctx.prev_source,
				 log_ctx.line, log_ctx.cut);
	log_ctx.cut = false;
	if (r1_hit >= 0)
		crownlte_tee_r1_stop("swd log", mc_r1_stop_patterns[r1_hit]);

	if (log_ctx.prev_source)
		/* TEE user-space */
#ifdef TBASE_CORE_SWITCHER
		dev_info(g_ctx.mcd, "%03x(%u)|%s\n", log_ctx.prev_source,
			 cpuid, log_ctx.line);
#else
		dev_info(g_ctx.mcd, "%03x|%s\n", log_ctx.prev_source,
			 log_ctx.line);
#endif
	else
		/* TEE kernel */
#ifdef TBASE_CORE_SWITCHER
		dev_info(g_ctx.mcd, "mtk(%u)|%s\n", cpuid, log_ctx.line);
#else
		dev_info(g_ctx.mcd, "mtk|%s\n", log_ctx.line);
#endif
	log_ctx.line[0] = '\0';
	log_ctx.line_len = 0;
}

/*
 * Collect chars in log_ctx.line buffer and output the buffer when it is full.
 * No locking needed because only "mobicore_log" thread updates this buffer.
 */
static inline void log_char(char ch, u16 source, u32 cpuid)
{
	if (ch == '\0')
		return;

	if (ch == '\n' || ch == '\r') {
		log_eol(source, cpuid);
		return;
	}

	if (log_ctx.line_len >= LOG_LINE_SIZE || source != log_ctx.prev_source) {
		log_ctx.cut = log_ctx.line_len >= LOG_LINE_SIZE &&
			      source == log_ctx.prev_source;
		log_eol(source, cpuid);
	}

	log_ctx.line[log_ctx.line_len++] = ch;
	log_ctx.line[log_ctx.line_len] = 0;
	log_ctx.prev_source = source;
}

static inline void log_string(u32 ch, u16 source, u32 cpuid)
{
	while (ch) {
		log_char(ch & 0xFF, source, cpuid);
		ch >>= 8;
	}
}

static inline void log_number(u32 format, u32 value, u16 source, u32 cpuid)
{
	int width = (format & LOG_LENGTH_MASK) >> LOG_LENGTH_SHIFT;
	char fmt[16];
	char buffer[32];
	const char *reader = buffer;

	if (format & LOG_INTEGER_DECIMAL)
		if (format & LOG_INTEGER_SIGNED)
			snprintf(fmt, sizeof(fmt), "%%%ud", width);
		else
			snprintf(fmt, sizeof(fmt), "%%%uu", width);
	else
		snprintf(fmt, sizeof(fmt), "%%0%ux", width);

	snprintf(buffer, sizeof(buffer), fmt, value);
	while (*reader)
		log_char(*reader++, source, cpuid);
}

/* @msg is a private copy (mc_log_drain), never the shared buffer */
static void log_msg(const struct mc_logmsg *msg)
{
	int log_type = msg->ctrl & LOG_TYPE_MASK;
	int cpuid = ((msg->ctrl & LOG_CPUID_MASK) >> LOG_CPUID_SHIFT);

	switch (log_type) {
	case LOG_TYPE_CHAR:
		log_string(msg->log_data, msg->source, cpuid);
		break;
	case LOG_TYPE_INTEGER:
		log_number(msg->ctrl, msg->log_data, msg->source, cpuid);
		break;
	}
	if (msg->ctrl & LOG_EOL)
		log_eol(msg->source, cpuid);
}

/*
 * crownlte TEE R1 (Sol R1-S1): the SWd owns the whole trace buffer, header
 * included. mc_log_drain() (logging_reader.h) fetches version, length and
 * head once per run, validates that snapshot, wraps with it only and copies
 * each whole message before decoding it; a bad snapshot stops forwarding.
 */
static void log_worker(struct work_struct *work)
{
	static DEFINE_MUTEX(local_mutex);
	u32 version, length, head;
	int ret;

	mutex_lock(&local_mutex);
	if (log_ctx.dead)
		goto out;
	ret = mc_log_drain(log_ctx.trace_buf, BIT(LOG_BUF_ORDER) * PAGE_SIZE,
			   &log_ctx.tail, &version, &length, &head, log_msg);
	if (ret == MC_LOG_BAD_VERSION) {
		mc_dev_err("Bad log data v%u (exp. v%d), stop",
			   version, MC_LOG_VERSION);
		log_ctx.dead = true;
	} else if (ret) {
		mc_dev_err("Bad log header head %u length %u tail %u, stop",
			   head, length, log_ctx.tail);
		log_ctx.dead = true;
	}
out:
	mutex_unlock(&local_mutex);
}

/*
 * Wake up the log reader thread
 * This should be called from the places where calls into MobiCore have
 * generated some logs(eg, yield, SIQ...)
 */
void mc_logging_run(void)
{
	/* a hint only: log_worker() validates its own snapshot */
	if (log_ctx.enabled && !log_ctx.dead &&
	    READ_ONCE(log_ctx.trace_buf->head) != log_ctx.tail)
		schedule_work(&log_ctx.work);
}

/*
 * crownlte: boot self-test view of the shared trace buffer header. Plain
 * reads of NWd RAM, no SMC.
 */
/*
 * crownlte TEE R1: DT "samsung,tee-swd-log" turns SWd log forwarding on
 * from probe (4.9 and the other 6.12 DTBs: off, debugfs swd_debug only).
 */
void mc_logging_enable(void)
{
	log_ctx.enabled = true;
}

void mc_logging_get_selftest_info(struct mc_logging_selftest_info *info)
{
	memset(info, 0, sizeof(*info));
	if (!log_ctx.trace_page)
		return;

	info->pa = virt_to_phys((void *)log_ctx.trace_page);
	info->size = BIT(LOG_BUF_ORDER) * PAGE_SIZE;
	info->shared = log_ctx.buffer_is_shared;
	info->version = READ_ONCE(log_ctx.trace_buf->version);
	info->length = READ_ONCE(log_ctx.trace_buf->length);
	info->head = READ_ONCE(log_ctx.trace_buf->head);
}

int mc_logging_start(void)
{
	int ret = mc_fc_mem_trace(virt_to_phys((void *)(log_ctx.trace_page)),
				  BIT(LOG_BUF_ORDER) * PAGE_SIZE);

	if (ret) {
		mc_dev_err("shared traces setup failed");
		return ret;
	}

	log_ctx.buffer_is_shared = true;
	mc_dev_devel("fc_log version %u", log_ctx.trace_buf->version);
	mc_logging_run();
	return 0;
}

void mc_logging_stop(void)
{
	if (!mc_fc_mem_trace(0, 0))
		log_ctx.buffer_is_shared = false;

	mc_logging_run();
	flush_work(&log_ctx.work);
}

/*
 * Setup MobiCore kernel log. It assumes it's running on CORE 0!
 * The fastcall will complain is that is not the case!
 */
int mc_logging_init(void)
{
	/*
	 * We are going to map this buffer into virtual address space in SWd.
	 * To reduce complexity there, we use a contiguous buffer.
	 */
	log_ctx.trace_page = __get_free_pages(GFP_KERNEL | __GFP_ZERO,
					      LOG_BUF_ORDER);
	if (!log_ctx.trace_page)
		return -ENOMEM;

	INIT_WORK(&log_ctx.work, log_worker);
	log_ctx.enabled = false;
	debugfs_create_bool("swd_debug", 0600, g_ctx.debug_dir,
			    &log_ctx.enabled);
	return 0;
}

void mc_logging_exit(void)
{
	/*
	 * This is not racey as the only caller for mc_logging_run is the
	 * scheduler which gets stopped before us, and long before we exit.
	 */
	if (!log_ctx.buffer_is_shared)
		free_pages(log_ctx.trace_page, LOG_BUF_ORDER);
	else
		mc_dev_err("log buffer unregister not supported");
}
