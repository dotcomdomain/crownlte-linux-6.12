// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2011 Samsung Electronics.
 *
 * modem_v1 helpers: crownlte 6.12 forward port of 4.9 K49
 * drivers/misc/modem_v1/modem_utils.c (Documentation/crownlte/modem-1.md).
 *
 * 6.12 differences, all deliberate:
 *  - every packet/payload printer is gone (mif_pkt, pr_buffer, pr_skb,
 *    mif_print_data, mif_dump2format*, print_ipv4_packet, the IPC logger's
 *    payload blocks): FMT frames can carry subscriber identifiers and the
 *    project's pstore/serial captures leave the phone. The dflags and
 *    wakeup_dflags parameters stay (same sysfs paths) but select nothing;
 *  - no file I/O from the kernel (mif_open_file & co.), no GPIO export,
 *    no exynos-snapshot / ACPM log stop, no CP RAM logging SMC (D10), no
 *    net/core zero-copy free hook (ZMB frames are always copied);
 *  - free_mif_buff() checks and clears the cell under the lock (4.9 tested
 *    it unlocked, so two frees of one cell could both pass) and refuses a
 *    pointer past the pool (4.9 accepted buffer_start + buffer_size).
 */

#include <linux/bitops.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/sched/clock.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/time64.h>
#include <linux/timekeeping.h>

#include "modem_prj.h"
#include "modem_utils.h"

/* 4.9 packet-log selectors: kept for the sysfs ABI, they select nothing */
static unsigned long dflags;
module_param(dflags, ulong, 0664);
MODULE_PARM_DESC(dflags, "modem_v1 debug flags (no effect on 6.12)");

static unsigned long wakeup_dflags;
module_param(wakeup_dflags, ulong, 0664);
MODULE_PARM_DESC(wakeup_dflags, "modem_v1 wakeup debug flags (no effect on 6.12)");

struct mif_buff_mng *g_mif_buff_mng;

void get_utc_time(struct utc_time *utc)
{
	struct timespec64 ts;
	struct tm tm;

	ktime_get_real_ts64(&ts);
	time64_to_tm(ts.tv_sec, 0, &tm);
	utc->year = 1900 + (u32)tm.tm_year;
	utc->mon = 1 + tm.tm_mon;
	utc->day = tm.tm_mday;
	utc->hour = tm.tm_hour;
	utc->min = tm.tm_min;
	utc->sec = tm.tm_sec;
	utc->us = (u32)(ts.tv_nsec / NSEC_PER_USEC);
}

/* IOCTL_MIF_LOG_DUMP: the IPC logger holds metadata only (iod/link names) */
int mif_dump_log(struct modem_shared *msd, struct io_device *iod)
{
	unsigned long read_len = 0;
	unsigned long flags;

	spin_lock_irqsave(&msd->lock, flags);
	while (read_len < MAX_MIF_BUFF_SIZE) {
		struct sk_buff *skb;

		skb = alloc_skb(MAX_IPC_SKB_SIZE, GFP_ATOMIC);
		if (!skb) {
			mif_err("ERR! alloc_skb fail\n");
			spin_unlock_irqrestore(&msd->lock, flags);
			return -ENOMEM;
		}
		memcpy(skb_put(skb, MAX_IPC_SKB_SIZE),
			msd->storage.addr + read_len, MAX_IPC_SKB_SIZE);
		skb_queue_tail(&iod->sk_rx_q, skb);
		read_len += MAX_IPC_SKB_SIZE;
		wake_up(&iod->wq);
	}
	spin_unlock_irqrestore(&msd->lock, flags);
	return 0;
}

void _mif_com_log(enum mif_log_id id,
	struct modem_shared *msd, const char *format, ...)
{
	struct mif_common_block *block;
	unsigned long flags;
	va_list args;

	spin_lock_irqsave(&msd->lock, flags);

	block = (struct mif_common_block *)
		(msd->storage.addr + (MAX_LOG_SIZE * msd->storage.cnt));
	msd->storage.cnt = ((msd->storage.cnt + 1) < MAX_LOG_CNT) ?
		msd->storage.cnt + 1 : 0;

	block->id = id;
	block->time = local_clock();

	va_start(args, format);
	vsnprintf(block->buff, MAX_COM_LOG_SIZE, format, args);
	va_end(args);

	spin_unlock_irqrestore(&msd->lock, flags);
}

void set_wakeup_packet_log(bool enable)
{
}

void insert_iod_with_channel(struct modem_shared *msd, unsigned int channel,
			     struct io_device *iod)
{
	unsigned int idx = msd->num_channels;

	if (channel >= ARRAY_SIZE(msd->ch2iod) || idx >= ARRAY_SIZE(msd->ch))
		return;
	msd->ch2iod[channel] = iod;
	msd->ch[idx] = channel;
	msd->num_channels++;
}

struct io_device *insert_iod_with_format(struct modem_shared *msd,
		enum dev_format format, struct io_device *iod)
{
	struct rb_node **p = &msd->iodevs_tree_fmt.rb_node;
	struct rb_node *parent = NULL;

	while (*p) {
		struct io_device *iodev;

		parent = *p;
		iodev = rb_entry(parent, struct io_device, node_fmt);
		if (format < iodev->format)
			p = &(*p)->rb_left;
		else if (format > iodev->format)
			p = &(*p)->rb_right;
		else
			return iodev;
	}

	rb_link_node(&iod->node_fmt, parent, p);
	rb_insert_color(&iod->node_fmt, &msd->iodevs_tree_fmt);
	return NULL;
}

void iodevs_for_each(struct modem_shared *msd, action_fn action, void *args)
{
	int i;

	for (i = 0; i < msd->num_channels; i++) {
		u8 ch = msd->ch[i];
		struct io_device *iod = msd->ch2iod[ch];

		action(iod, args);
	}
}

void iodev_netif_wake(struct io_device *iod, void *args)
{
	if (iod->io_typ == IODEV_NET && iod->ndev) {
		netif_wake_queue(iod->ndev);
		mif_info("%s\n", iod->name);
	}
}

void iodev_netif_stop(struct io_device *iod, void *args)
{
	if (iod->io_typ == IODEV_NET && iod->ndev) {
		netif_stop_queue(iod->ndev);
		mif_info("%s\n", iod->name);
	}
}

void netif_tx_flowctl(struct modem_shared *msd, bool tx_stop)
{
	struct io_device *iod;

	spin_lock(&msd->active_list_lock);
	list_for_each_entry(iod, &msd->activated_ndev_list, node_ndev) {
		if (tx_stop)
			netif_stop_subqueue(iod->ndev, 0);
		else
			netif_wake_subqueue(iod->ndev, 0);
	}
	spin_unlock(&msd->active_list_lock);
}

void stop_net_ifaces(struct link_device *ld)
{
	unsigned long flags;

	spin_lock_irqsave(&ld->netif_lock, flags);

	if (!atomic_read(&ld->netif_stopped)) {
		if (ld->msd)
			netif_tx_flowctl(ld->msd, true);

		atomic_set(&ld->netif_stopped, 1);
	}

	spin_unlock_irqrestore(&ld->netif_lock, flags);
}

void resume_net_ifaces(struct link_device *ld)
{
	unsigned long flags;

	spin_lock_irqsave(&ld->netif_lock, flags);

	if (atomic_read(&ld->netif_stopped) != 0) {
		if (ld->msd)
			netif_tx_flowctl(ld->msd, false);

		complete_all(&ld->raw_tx_resumed);
		atomic_set(&ld->netif_stopped, 0);
	}

	spin_unlock_irqrestore(&ld->netif_lock, flags);
}

/* ipv4 string to be32 (big endian 32bits integer); 0 when errors occurred */
__be32 ipv4str_to_be32(const char *ipv4str, size_t count)
{
	unsigned char ip[4];
	char ipstr[16]; /* == strlen("xxx.xxx.xxx.xxx") + 1 */
	char *next = ipstr;
	int i;

	strscpy(ipstr, ipv4str, ARRAY_SIZE(ipstr));

	for (i = 0; i < 4; i++) {
		char *p;

		p = strsep(&next, ".");
		if (!p || kstrtou8(p, 10, &ip[i]) < 0)
			return 0; /* == 0.0.0.0 */
	}

	return *((__be32 *)ip);
}

void mif_init_irq(struct modem_irq *irq, unsigned int num, const char *name,
		  unsigned long flags)
{
	spin_lock_init(&irq->lock);
	irq->num = num;
	strscpy(irq->name, name, MAX_NAME_LEN);
	irq->flags = flags;
	mif_info("name:%s num:%d flags:0x%08lX\n", name, num, flags);
}

/* device-managed: freed (and synchronised) when @dev's probe fails */
int mif_request_irq(struct device *dev, struct modem_irq *irq,
		    irq_handler_t isr, void *data)
{
	int ret;

	ret = devm_request_irq(dev, irq->num, isr, irq->flags, irq->name, data);
	if (ret) {
		mif_err("%s: ERR! request_irq fail (%d)\n", irq->name, ret);
		return ret;
	}

	irq->active = true;
	irq->registered = true;
	mif_info("%s(#%d) handler registered (flags:0x%08lX)\n",
		irq->name, irq->num, irq->flags);

	return 0;
}

void mif_enable_irq(struct modem_irq *irq)
{
	unsigned long flags;

	if (!irq->registered)
		return;

	spin_lock_irqsave(&irq->lock, flags);

	if (irq->active) {
		mif_err("%s(#%d) is already active <%pS>\n",
			irq->name, irq->num, CALLER);
		goto exit;
	}

	enable_irq(irq->num);

	irq->active = true;

	mif_info("%s(#%d) is enabled <%pS>\n",
		irq->name, irq->num, CALLER);

exit:
	spin_unlock_irqrestore(&irq->lock, flags);
}

void mif_disable_irq(struct modem_irq *irq)
{
	unsigned long flags;

	if (!irq->registered)
		return;

	spin_lock_irqsave(&irq->lock, flags);

	if (!irq->active) {
		mif_err("%s(#%d) is not active <%pS>\n",
			irq->name, irq->num, CALLER);
		goto exit;
	}

	disable_irq_nosync(irq->num);

	irq->active = false;

	mif_info("%s(#%d) is disabled <%pS>\n",
		irq->name, irq->num, CALLER);

exit:
	spin_unlock_irqrestore(&irq->lock, flags);
}

struct mif_buff_mng *init_mif_buff_mng(unsigned char *buffer_start,
	unsigned int buffer_size, unsigned int cell_size)
{
	struct mif_buff_mng *bm;

	if (buffer_start == NULL || buffer_size == 0 || cell_size == 0) {
		mif_err("init_mif_buff_mng parameter ERR!\n");
		return NULL;
	}

	mif_info("Init mif_buffer management - size:%u, cell_size:%u\n",
		buffer_size, cell_size);

	bm = kzalloc(sizeof(struct mif_buff_mng), GFP_KERNEL);
	if (bm == NULL)
		return NULL;

	bm->buffer_start = buffer_start;
	bm->buffer_end = buffer_start + buffer_size;
	bm->buffer_size = buffer_size;
	bm->cell_size = cell_size;
	bm->cell_count = buffer_size / cell_size;
	bm->free_cell_count = bm->cell_count;
	bm->used_cell_count = 0;

	bm->current_map_index = 0;
	bm->buffer_map_size = (unsigned int)(bm->cell_count /
			MIF_BITS_FOR_MAP_CELL) + 1;
	bm->buffer_map = kcalloc(bm->buffer_map_size, MIF_BUFF_MAP_CELL_SIZE,
				 GFP_KERNEL);
	if (bm->buffer_map == NULL) {
		kfree(bm);
		return NULL;
	}

	mif_info("cell_count:%u, map_size:%u\n", bm->cell_count,
		 bm->buffer_map_size);

	spin_lock_init(&bm->lock);

	return bm;
}

static bool mif_buff_find(struct mif_buff_mng *bm, unsigned int from,
			  unsigned int to, unsigned int *location)
{
	unsigned int i;

	for (i = from; i < to; i++) {
		uint64_t test_map = ~(uint64_t)bm->buffer_map[i];
		int last_bit_set = fls64(test_map);
		unsigned int j;

		if (last_bit_set == 0)
			continue;
		j = MIF_BITS_FOR_MAP_CELL - last_bit_set;
		if ((i * MIF_BITS_FOR_MAP_CELL) + j >= bm->cell_count)
			return false;
		bm->buffer_map[i] |= (uint64_t)(MIF_64BIT_FIRST_BIT >> j);
		bm->current_map_index = i;
		*location = (i * MIF_BITS_FOR_MAP_CELL) + j;
		return true;
	}
	return false;
}

void *alloc_mif_buff(struct mif_buff_mng *bm)
{
	unsigned int location;
	unsigned long flags;
	bool found;

	if (bm == NULL || bm->buffer_map == NULL)
		return NULL;

	spin_lock_irqsave(&bm->lock, flags);
	if (bm->free_cell_count == 0) {
		spin_unlock_irqrestore(&bm->lock, flags);
		return NULL;
	}
	found = mif_buff_find(bm, bm->current_map_index, bm->buffer_map_size,
			      &location) ||
		mif_buff_find(bm, 0, bm->current_map_index, &location);
	if (!found) {
		spin_unlock_irqrestore(&bm->lock, flags);
		return NULL;
	}
	bm->free_cell_count--;
	bm->used_cell_count++;
	spin_unlock_irqrestore(&bm->lock, flags);

	return bm->buffer_start + (location * bm->cell_size);
}

int free_mif_buff(struct mif_buff_mng *bm, void *buffer)
{
	unsigned char *uc_buffer = (unsigned char *)buffer;
	unsigned long addr_diff;
	unsigned int location, i, j;
	unsigned long flags;

	if (bm == NULL)
		return -1;

	if (buffer == NULL)
		return 0;

	if (uc_buffer < bm->buffer_start || uc_buffer >= bm->buffer_end) {
		mif_err("ERR Buffer is not my pool one.\n");
		return -1;
	}
	addr_diff = uc_buffer - bm->buffer_start;
	location = addr_diff / bm->cell_size;
	if (location >= bm->cell_count) {
		mif_err("ERR Buffer is past the last cell.\n");
		return -1;
	}
	i = location / MIF_BITS_FOR_MAP_CELL;
	j = location % MIF_BITS_FOR_MAP_CELL;

	spin_lock_irqsave(&bm->lock, flags);
	if ((bm->buffer_map[i] & (MIF_64BIT_FIRST_BIT >> j)) == 0) {
		spin_unlock_irqrestore(&bm->lock, flags);
		mif_err("ERR Buffer is already freed\n");
		return -1;
	}
	bm->buffer_map[i] &= ~(MIF_64BIT_FIRST_BIT >> j);
	bm->free_cell_count++;
	bm->used_cell_count--;
	spin_unlock_irqrestore(&bm->lock, flags);

	return 0;
}
