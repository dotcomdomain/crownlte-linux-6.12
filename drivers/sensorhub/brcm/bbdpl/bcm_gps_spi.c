/******************************************************************************
 * Copyright (C) 2015 Broadcom Corporation
 *
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation version 2.
 *
 * This program is distributed "as is" WITHOUT ANY WARRANTY of any
 * kind, whether express or implied; without even the implied warranty
 * of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 ******************************************************************************/

#include <linux/module.h>
#include <linux/ioport.h>
#include <linux/device.h>
#include <linux/init.h>
#include <linux/sysrq.h>
#include <linux/console.h>
#include <linux/delay.h>
#include <linux/spi/spi.h>
#include <linux/kthread.h>
#include <linux/circ_buf.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/poll.h>
#include <linux/uaccess.h>
#include <linux/suspend.h>
#include <linux/kernel.h>
#include <linux/gpio/consumer.h>
#include <linux/miscdevice.h>
#include <linux/ktime.h>
#include <linux/unaligned.h>
#include <asm/io.h>
#include <asm/irq.h>

#include "bbd.h"
#include "bcm_gps_spi.h"


#ifdef CONFIG_SENSORS_SSP_BBD
extern void bbd_parse_asic_data(unsigned char *pucData, unsigned short usLen,
		void (*to_gpsd)(unsigned char *packet, unsigned short len, void *priv), void *priv);
#endif

void bcm4773_debug_info(void);
#include "../crownlte_shub_s2.h"
bool ssi_dbg = false;
bool ssi_dbg_pzc = false;
bool ssi_dbg_rng = false;

// SPI Streaming Protocol Control
int  g_bcm_bitrate = 12000;   // TODO: Need to read bitrate from bus driver spi.c. Just for startup info notification.
int  ssi_mode = 1;            //  0 - Half Duplex, 1 - Full Duplex (not supported yet)
int  ssi_len = 2;             //  1 = 1B, 2 = 2B
int  ssi_fc = 3;              //  0 - Flow Control Disabled, >0 - Flow Control Enabled and number of retries, 3 is preferred
int  ssi_tx_fail = 0;            // Calculating TX transfer failure operation in bus driver, reset in bcm_ssi_open()
int  ssi_tx_fc_retries = 0;      // Calculating TX fc retries, reset in bcm_ssi_open()
int  ssi_tx_fc_retry_errors = 0; // Calculating TX fc errors, reset in bcm_ssi_open()
int  ssi_tx_fc_retry_delays = 0; // Calculating TX fc retry delays, reset in bcm_ssi_open()
int  ssi_pm_semaphore = 0;       // Suspend/Resume semaphore
static bool g_bcm_debug_fc = false;  // TODO: Should be false by default. It is only internal debug
unsigned long g_rx_buffer_avail_bytes = HSI_PZC_MAX_RX_BUFFER; // Should be more MAX_SPI_FRAME_LEN. See below

static struct bcm_spi_priv *g_bcm_gps;

/* Sol R5 #1: SSI transaction passes per worker run before it requeues itself */
#define BCM_WORK_MAX_PASSES	64

/* Sol R4: per open file of /dev/ttyBCM: the device and the file's session */
struct bcm_spi_file {
	struct bcm_spi_priv *priv;
	struct s2_session *sess;
};

struct bcm_spi_priv *bcm_get_bcm_gps(void)
{
	return g_bcm_gps;
}

#if CONFIG_MEM_CORRUPT_CHECK
void bcm_ssi_clear_mem_corruption(struct bcm_spi_priv *priv)
{
    int i; 
    unsigned char pattern_ch = CONFIG_MEM_PATTERN;
    for (i=0; i< CONFIG_MEM_CORRUPT_CHECK; i++)
    {
        priv->chk_mem_frame_1[i] = pattern_ch;
        priv->chk_mem_frame_2[i] = pattern_ch;
        priv->chk_mem_frame_3[i] = pattern_ch;
        pattern_ch += CONFIG_MEM_ADD;
    }
}

void bcm_ssi_check_mem_corruption(struct bcm_spi_priv *priv)
{
    int i; 
    unsigned char pattern_ch = CONFIG_MEM_PATTERN;
    for (i=0; i< CONFIG_MEM_CORRUPT_CHECK; i++)
    {
        if ( priv->chk_mem_frame_1[i] != pattern_ch || priv->chk_mem_frame_2[i] != pattern_ch || priv->chk_mem_frame_3[i] != pattern_ch )
        {
            pr_err("[SSPBBD]: Memory corruption. [%d] chk_mem_frame_1[%pK]=0x%02X, chk_mem_frame_2[%pK]=0x%02X, chk_mem_frame_3[%pK]=0x%02X\n",
                i,
                priv->chk_mem_frame_1, priv->chk_mem_frame_1[i],
                priv->chk_mem_frame_2, priv->chk_mem_frame_2[i],
                priv->chk_mem_frame_3, priv->chk_mem_frame_3[i]
                );
        }
        pattern_ch += CONFIG_MEM_ADD;
    }
}
#endif    


#ifdef CONFIG_TRANSFER_STAT

void bcm_ssi_clear_trans_stat(struct bcm_spi_priv *priv)
{
	memset(priv->trans_stat,0,sizeof(priv->trans_stat));
}

void bcm_ssi_print_trans_stat(struct bcm_spi_priv *priv)
{
	char buf[512];
	char *p = buf;

	struct bcm_spi_transfer_stat *trans = &priv->trans_stat[0];
	p = buf;

	p += sprintf(p,"[SSPBBD]: DBG SPI @ TX: <255B = %d, <1K = %d, <2K = %d, <4K = %d, <8K = %d, <16K = %d, <32K = %d, <64K = %d",
			trans->len_255,trans->len_1K,trans->len_2K,trans->len_4K,trans->len_8K,trans->len_16K,trans->len_32K,trans->len_64K);
	pr_info("%s\n",buf);

	trans = &priv->trans_stat[1];
	p = buf;
	p += sprintf(p,"[SSPBBD]: DBG SPI @ RX: <255B = %d, <1K = %d, <2K = %d, <4K = %d, <8K = %d, <16K = %d, <32K = %d, <64K = %d",
			trans->len_255,trans->len_1K,trans->len_2K,trans->len_4K,trans->len_8K,trans->len_16K,trans->len_32K,trans->len_64K);

	pr_info("%s\n",buf);

	if ( priv->tx_strm.ctrl_byte & SSI_FLOW_CONTROL_ENABLED ) {
		p = buf;
		p += sprintf(p,"[SSPBBD]: DBG SPI @ FC: fail = %d, retries = %d, retry: errors = %d delays = %d, pm = %d",
				ssi_tx_fail,ssi_tx_fc_retries,ssi_tx_fc_retry_errors,ssi_tx_fc_retry_delays,ssi_pm_semaphore);
		pr_info("%s\n",buf);
	}
}

static void bcm_ssi_calc_trans_stat(struct bcm_spi_transfer_stat *trans,unsigned short length)
{
	if ( length <= 255 ) {
		trans->len_255++;
	} else if ( length <=  1024 ) {
		trans->len_1K++;
	} else if ( length <=  (2*1024) ) {
		trans->len_2K++;
	}  else if ( length <= (4*1024) ) {
		trans->len_4K++;
	}  else if ( length <= (8*1024) ) {
		trans->len_8K++;
	}  else if ( length <= (16*1024) ) {
		trans->len_16K++;
	}   else if ( length <= (32*1024) ) {
		trans->len_32K++;
	} else {
		trans->len_64K++;
	}
}
#endif // CONFIG_TRANSFER_STAT

unsigned long m_ulRxBufferBlockSize[4] = {32,256,1024 * 2, 1024 *16};

static unsigned long bcm_ssi_chk_pzc(struct bcm_spi_priv *priv, unsigned char stat_byte, bool bprint)
{
	char acB[512] = {0};
	char *p = acB;

	unsigned long rx_buffer_blk_bytes  =  m_ulRxBufferBlockSize[(unsigned short)((stat_byte & HSI_F_MOSI_CTRL_SZE_MASK) >> HSI_F_MOSI_CTRL_SZE_SHIFT)];
	unsigned long rx_buffer_blk_counts = ((unsigned long)((stat_byte & HSI_F_MOSI_CTRL_CNT_MASK) >> HSI_F_MOSI_CTRL_CNT_SHIFT));
	acB[0] = 0;

	g_rx_buffer_avail_bytes = rx_buffer_blk_bytes * rx_buffer_blk_counts;

	if (bprint) {
		if ( stat_byte & HSI_F_MOSI_CTRL_PE_MASK ) {
			p += snprintf(p,sizeof(acB) - (p - acB),"[SSPBBD]: DBG SPI @ PZC: rx stat 0x%02x%s avail %lu",
					stat_byte, stat_byte & HSI_F_MOSI_CTRL_PE_MASK ? "(PE)": "   ",g_rx_buffer_avail_bytes);
		}

#ifdef CONFIG_REG_IO
	if ( stat_byte & HSI_F_MOSI_CTRL_PE_MASK ) {
		unsigned char regval;
		RegRead( priv,  "HSI_ERROR_STATUS(R) ", HSI_ERROR_STATUS, &regval, 1 );

		if (likely(ssi_dbg_pzc) || (regval & HSI_ERROR_STATUS_STRM_FIFO_OVFL) )
			p += snprintf(p,sizeof(acB) - (p - acB), ", (rx_strm_fifo_ovfl)");

		bcm_hsi_error_status_clear(priv);
	}
#endif // CONFIG_REG_IO

		if ( acB[0] )
			pr_info("%s\n",acB);
	}

	return g_rx_buffer_avail_bytes;
}


//--------------------------------------------------------------
//
//			   File Operations
//
//--------------------------------------------------------------
static int bcm_spi_do_open(struct inode *inode, struct file *filp)
{
	/* Initially, file->private_data points device itself and we can get our priv structs from it. */
	struct bcm_spi_priv *priv = container_of(filp->private_data, struct bcm_spi_priv, misc);
	struct bcm_spi_strm_protocol *strm;
	unsigned long int flags;
	unsigned char fc_mask, len_mask, duplex_mask;
	struct s2_session *sess;
	struct bcm_spi_file *bf;

	pr_info("%s++\n", __func__);

	/*
	 * crownlte S2 (Sol R1 #3a): only the pinned vendor lhd (identity handed
	 * over by the setup task), and only one opener at a time. Sol R4: if the
	 * previous lhd execution died while its ttyBCM file survives elsewhere,
	 * the open has already retired that session and quiesced the transport.
	 */
	sess = crownlte_shub_s2_trusted_open("ttyBCM");
	if (IS_ERR(sess))
		return PTR_ERR(sess);
	bf = kzalloc(sizeof(*bf), GFP_KERNEL);
	if (!bf) {
		crownlte_shub_s2_trusted_close(sess);
		return -ENOMEM;
	}
	bf->priv = priv;
	bf->sess = sess;
	if (test_and_set_bit(0, &priv->open_bit)) {
		crownlte_shub_s2_trusted_close(sess);
		kfree(bf);
		pr_err("[SSPBBD]: ttyBCM already open: refused\n");
		return -EBUSY;
	}

	/*
	 * crownlte S2 (Sol R1 #2): quiesce. HOST_REQ stays disabled and no
	 * rx/tx work runs until the protocol state, the ring buffers, the TX
	 * policy and the register dump are complete; the IRQ is enabled last.
	 */
	spin_lock_irqsave(&priv->irq_lock, flags);
	priv->busy = false;
	if (atomic_xchg(&priv->irq_enabled, 0))
		disable_irq_nosync(priv->spi->irq);
	spin_unlock_irqrestore(&priv->irq_lock, flags);
	synchronize_irq(priv->spi->irq);
	cancel_work_sync((struct work_struct *)&priv->rx_work);
	cancel_work_sync((struct work_struct *)&priv->tx_work);

	mutex_lock(&priv->xfer_lock);
	mutex_lock(&priv->wlock);
	mutex_lock(&priv->rlock);

	/* Reset circ buffer */
	priv->read_buf.head = priv->read_buf.tail = 0;
	priv->write_buf.head = priv->write_buf.tail = 0;
	bbd_tl_filter_reset(priv->txf);
	atomic_set(&priv->rx_stalled, 0);
	/* Sol R8 S3: framing only; a running hub keeps its reliable sequence */
	bbd_parse_asic_reset_framing();

	priv->packet_received = 0;

	filp->private_data = bf;
#ifdef DEBUG_1HZ_STAT
	bbd_enable_stat();
#endif


	strm = &priv->tx_strm;
	strm->pckt_len = ssi_len == 2 ? 2:1;
	len_mask = ssi_len == 2 ? SSI_PCKT_2B_LENGTH:SSI_PCKT_1B_LENGTH;
	duplex_mask = ssi_mode != 0 ? SSI_MODE_FULL_DUPLEX: SSI_MODE_HALF_DUPLEX;

	fc_mask = SSI_FLOW_CONTROL_DISABLED;
	strm->fc_len = 0;
	if (ssi_fc) {
		fc_mask = SSI_FLOW_CONTROL_ENABLED;
		strm->fc_len = ssi_len == 2 ? 2:1;
	} else if ( ssi_mode == 0 ) {
		// SSI_MODE_HALF_DUPLEX;
		strm->pckt_len = 0;
	}
	strm->ctrl_len = strm->pckt_len + strm->fc_len + 1; // 1 for tx cmd byte

	strm->frame_len = ssi_len == 2 ? MAX_SPI_FRAME_LEN : MIN_SPI_FRAME_LEN;
	strm->ctrl_byte = duplex_mask | SSI_MODE_STREAM | len_mask | SSI_WRITE_TRANS | fc_mask;

	// TX SPI Streaming Protocol in details
	pr_info("[SSPBBD]: tx ctrl %02X: total %d = len %d + fc %d + cmd 1\n",
			strm->ctrl_byte, strm->ctrl_len, strm->pckt_len, strm->fc_len);

	strm = &priv->rx_strm;
	strm->pckt_len = ssi_len == 2 ? 2:1;
	strm->fc_len = 0;
	strm->ctrl_len = strm->pckt_len + strm->fc_len + 1; // 1 for rx stat byte
	strm->frame_len = ssi_len == 2 ? MAX_SPI_FRAME_LEN : MIN_SPI_FRAME_LEN;
	strm->ctrl_byte = duplex_mask | SSI_MODE_STREAM | len_mask | (ssi_mode == SSI_MODE_FULL_DUPLEX ? SSI_WRITE_TRANS : SSI_READ_TRANS);

	// RX SPI Streaming Protocol in details
	pr_info("[SSPBBD]: rx ctrl %02X: total %d = len %d + fc %d + stat 1\n",
			strm->ctrl_byte, strm->ctrl_len, strm->pckt_len, strm->fc_len);

	pr_info("[SSPBBD]: SPI @ %d: %s Duplex Strm mode, %dB Len, %s FC, Frame Len %u : tx ctrl %02X, rx ctrl %02X\n",
			g_bcm_bitrate,
			ssi_mode  != 0 ? "Full": "Half",
			ssi_len       == 2 ? 2:1,
			ssi_fc  != 0 ? "with" : "w/o",
			strm->frame_len,
			priv->tx_strm.ctrl_byte, priv->rx_strm.ctrl_byte);

#ifdef CONFIG_REG_IO
	{
		unsigned regval[8];
		bcm_reg32Iread( priv,"HSI_CTRL " ,HSI_CTRL, regval,4 );
		bcm_reg32Iread( priv,"RNGDMA_RX" ,HSI_RNGDMA_RX_BASE_ADDR, regval,4 );
		bcm_reg32Iread( priv,"RNGDMA_TX" ,HSI_RNGDMA_TX_BASE_ADDR, regval,4 );
		bcm_reg32Iread( priv,"ADL_ABR  " ,HSI_ADL_ABR_CONTROL    , regval,4 );
	}
#endif

#if CONFIG_MEM_CORRUPT_CHECK
	bcm_ssi_clear_mem_corruption(priv);
#endif

#ifdef CONFIG_TRANSFER_STAT
	bcm_ssi_clear_trans_stat(priv);
#endif
	ssi_tx_fail       = 0;
	ssi_tx_fc_retries = 0;
	ssi_tx_fc_retry_errors = 0;
	ssi_tx_fc_retry_delays = 0;
	ssi_pm_semaphore = 0;
	g_rx_buffer_avail_bytes = HSI_PZC_MAX_RX_BUFFER;

	mutex_unlock(&priv->rlock);
	mutex_unlock(&priv->wlock);
	mutex_unlock(&priv->xfer_lock);

	/* init complete: now HOST_REQ may start rx work */
	priv->irq_wake = !enable_irq_wake(priv->spi->irq);
	spin_lock_irqsave(&priv->irq_lock, flags);
	priv->busy = true;
	if (!atomic_read(&priv->suspending) && !atomic_xchg(&priv->irq_enabled, 1))
		enable_irq(priv->spi->irq);
	spin_unlock_irqrestore(&priv->irq_lock, flags);

	crownlte_shub_s2_open_done(sess);	/* Sol R14-S4 */
	pr_info("%s--\n", __func__);
	return 0;
}

/*
 * Sol R4: the session that had /dev/ttyBCM open was retired while that file
 * survives elsewhere. Quiesce exactly as bcm_spi_release() would (HOST_REQ
 * off, IRQ synced, rx/tx work drained), empty both rings and the TX policy
 * under the transaction lock, and free the single-opener slot, so the next
 * session's open re-initialises a clean transport. The stale file's own
 * release then touches nothing.
 */
void bcm_spi_session_retired(void)
{
	struct bcm_spi_priv *priv = g_bcm_gps;
	unsigned long int flags;

	if (!priv)
		return;
	if (!test_bit(0, &priv->open_bit)) {
		/*
		 * Sol R8 S3: closed transport (final close): no RX worker runs;
		 * the next session's hub link starts from scratch all the same
		 */
		mutex_lock(&priv->xfer_lock);
		bbd_parse_asic_reset_framing();
		bbd_parse_asic_reset_link();
		mutex_unlock(&priv->xfer_lock);
		return;
	}
	spin_lock_irqsave(&priv->irq_lock, flags);
	priv->busy = false;
	if (atomic_xchg(&priv->irq_enabled, 0))
		disable_irq_nosync(priv->spi->irq);
	spin_unlock_irqrestore(&priv->irq_lock, flags);
	synchronize_irq(priv->spi->irq);
	cancel_work_sync((struct work_struct *)&priv->rx_work);
	cancel_work_sync((struct work_struct *)&priv->tx_work);
	if (priv->irq_wake)
		disable_irq_wake(priv->spi->irq);
	priv->irq_wake = false;

	mutex_lock(&priv->xfer_lock);
	mutex_lock(&priv->wlock);
	mutex_lock(&priv->rlock);
	priv->read_buf.head = priv->read_buf.tail = 0;
	priv->write_buf.head = priv->write_buf.tail = 0;
	bbd_tl_filter_reset(priv->txf);
	atomic_set(&priv->rx_stalled, 0);
	bbd_parse_asic_reset_framing();	/* Sol R7 audit */
	bbd_parse_asic_reset_link();	/* Sol R8 S3: the next session's hub starts again */
	gpiod_set_value(priv->mcu_req, 0);	/* bcm477x_bye() */
	mutex_unlock(&priv->rlock);
	mutex_unlock(&priv->wlock);
	mutex_unlock(&priv->xfer_lock);

	wake_up(&priv->poll_wait);
	clear_bit(0, &priv->open_bit);
	pr_info("[SSPBBD]: ttyBCM quiesced for the next session (HOST_REQ off, work drained, rings empty)\n");
}

/*
 * crownlte S2 (Sol R8 S3): the hub was powered on or a patch download
 * starts, so its transport restarts: framing and link state of the RX
 * decoder back to boot values, serialised with the RX worker by xfer_lock.
 * Sol R9-S4: also_reset (the SSP answer assembler) runs in the same
 * xfer_lock section, so no RX pass lands between the two resets. Lock order
 * xfer_lock -> ssp_pkt_lock -> pending_mutex, as in the RX worker.
 */
void bcm_spi_hub_restarted(const char *why, void (*also_reset)(void *), void *arg)
{
	struct bcm_spi_priv *priv = g_bcm_gps;

	if (!priv) {
		if (also_reset)
			also_reset(arg);
		return;
	}
	mutex_lock(&priv->xfer_lock);
	bbd_parse_asic_reset_framing();
	bbd_parse_asic_reset_link();
	if (also_reset)
		also_reset(arg);
	mutex_unlock(&priv->xfer_lock);
	pr_info("[SSPBBD]: hub restart (%s): RX link state reset, the next reliable packet sets the base\n", why);
}

/*
 * crownlte S2 (X2): run fn in an xfer_lock section, serialised with the RX
 * worker (which holds xfer_lock for a whole pass, decoder and SSP assembler
 * included). The caller must not hold xfer_lock.
 */
void bcm_spi_rx_serialized(void (*fn)(void *), void *arg)
{
	struct bcm_spi_priv *priv = g_bcm_gps;

	if (!priv) {
		fn(arg);
		return;
	}
	mutex_lock(&priv->xfer_lock);
	fn(arg);
	mutex_unlock(&priv->xfer_lock);
}

static int bcm_spi_do_release(struct inode *inode, struct file *filp)
{
	struct bcm_spi_file *bf = filp->private_data;
	struct bcm_spi_priv *priv = bf->priv;
	unsigned long int flags;

	pr_info("%s++\n", __func__);

	/* Sol R4: a stale file (retired session) touches nothing of the current one */
	if (crownlte_shub_s2_close_begin(bf->sess)) {
		/* crownlte S2 (Sol R1 #2): stop HOST_REQ and drain the worker first */
		spin_lock_irqsave(&priv->irq_lock, flags);
		priv->busy = false;
		if (atomic_xchg(&priv->irq_enabled, 0))
			disable_irq_nosync(priv->spi->irq);
		spin_unlock_irqrestore(&priv->irq_lock, flags);
		synchronize_irq(priv->spi->irq);
		cancel_work_sync((struct work_struct *)&priv->rx_work);
		cancel_work_sync((struct work_struct *)&priv->tx_work);

		if (priv->irq_wake)
			disable_irq_wake(priv->spi->irq);
		priv->irq_wake = false;

		mutex_lock(&priv->xfer_lock);
#if CONFIG_MEM_CORRUPT_CHECK
		bcm_ssi_check_mem_corruption(priv);
#endif

#ifdef CONFIG_TRANSFER_STAT
		bcm_ssi_print_trans_stat(priv);
#endif
		mutex_unlock(&priv->xfer_lock);

#ifdef DEBUG_1HZ_STAT
		bbd_disable_stat();
#endif
		bbd_tl_filter_reset(priv->txf);
		bbd_dlw_close("ttyBCM closed");

		clear_bit(0, &priv->open_bit);
	}
	crownlte_shub_s2_close_end(bf->sess);
	kfree(bf);

	pr_info("%s--\n", __func__);
	return 0;
}

static ssize_t bcm_spi_do_read(struct file *filp, char __user *buf, size_t size, loff_t *ppos)
{
	struct bcm_spi_file *bf = filp->private_data;
	struct bcm_spi_priv *priv = bf->priv;
	struct circ_buf *circ = &priv->read_buf;
	size_t rd_size = 0;

	/* Sol R2 #4 / R4: only the current session's lhd execution, untraced */
	if (crownlte_shub_s2_trusted_io(bf->sess, "ttyBCM"))
		return -EPERM;

	//pr_info("[SSPBBD] %s++\n", __func__);
	mutex_lock(&priv->rlock);

	/* Copy from circ buffer to user
	 * We may require 2 copies from [tail..end] and [end..head]
	 */
	do {
		size_t cnt_to_end = CIRC_CNT_TO_END(circ->head, circ->tail, BCM_SPI_READ_BUF_SIZE);
		size_t copied = min(cnt_to_end, size);

		WARN_ON(copy_to_user(buf + rd_size, (void *) circ->buf + circ->tail, copied));
		size -= copied;
		rd_size += copied;
		circ->tail = (circ->tail + copied) & (BCM_SPI_READ_BUF_SIZE-1);

	} while (size > 0 && CIRC_CNT(circ->head, circ->tail, BCM_SPI_READ_BUF_SIZE));
	mutex_unlock(&priv->rlock);

	/*
	 * Sol R5 #1: lhd made room: resume a paused RX. R17 (Sol R16-S1): inside
	 * the teardown gate (bcm_spi_read()), so serial_wq still exists here.
	 */
	if (rd_size && atomic_xchg(&priv->rx_stalled, 0) && READ_ONCE(priv->busy) &&
	    !atomic_read(&priv->suspending))
		queue_work(priv->serial_wq, (struct work_struct *)&priv->rx_work);

#ifdef DEBUG_1HZ_STAT
	bbd_update_stat(STAT_RX_LHD, rd_size);
#endif

	//pr_info("[SSPBBD] %s--(%zd bytes)\n", __func__, rd_size);
	return rd_size;
}

static ssize_t bcm_spi_do_write(struct file *filp, const char __user *buf, size_t size, loff_t *ppos)
{
	struct bcm_spi_file *bf = filp->private_data;
	struct bcm_spi_priv *priv = bf->priv;
	struct circ_buf *circ = &priv->write_buf;
	size_t done = 0, queued = 0;
	int refused = 0;

	/*
	 * crownlte S2 (Sol R1 #3b): every byte lhd writes passes the TX policy
	 * (bbd_tl_filter_tx(), bbd_rpc_lh.c). Only complete, valid transport
	 * frames that the policy accepts (and autobaud bytes) reach the TX
	 * ring; the rest is dropped with a log line and the write fails.
	 */
	/* Sol R2 #4 / R4: only the current session's lhd execution, untraced */
	if (crownlte_shub_s2_trusted_io(bf->sess, "ttyBCM"))
		return -EPERM;

	mutex_lock(&priv->wlock);
	while (done < size) {
		/*
		 * Sol R2 #3: feed only what the ring can take including what the
		 * policy retains (a partial frame or an opening ESC); the output
		 * then always fits and is copied in at most two bounded pieces.
		 */
		size_t room = bbd_tl_filter_room(priv->txf,
				CIRC_SPACE(circ->head, circ->tail, BCM_SPI_WRITE_BUF_SIZE));
		size_t chunk = min3(size - done, room, (size_t)BCM_TX_CHUNK), q = 0;
		int r;

		if (!chunk)
			break;
		if (copy_from_user(priv->wbounce, buf + done, chunk)) {
			if (!done) {
				mutex_unlock(&priv->wlock);
				return -EFAULT;
			}
			break;
		}
		r = bbd_tl_filter_tx_ring(priv->txf, priv->wbounce, chunk, circ,
					  BCM_SPI_WRITE_BUF_SIZE, priv->wout,
					  BCM_TX_CHUNK + bbd_tl_filter_max_pending(), &q);
		if (WARN_ON_ONCE(r < 0))
			break;
		refused += r;
		queued += q;
		done += chunk;
	}
	mutex_unlock(&priv->wlock);

	/* kick start rxtx thread */
	/* we don't want to queue work in suspending and shutdown */
	/* R17 (Sol R16-S1): inside the teardown gate (bcm_spi_write()): serial_wq exists */
	if (queued && !atomic_read(&priv->suspending))
		queue_work(priv->serial_wq, (struct work_struct *)&priv->tx_work);

#ifdef DEBUG_1HZ_STAT
	bbd_update_stat(STAT_TX_LHD, done);
#endif
	/*
	 * R13 F5: as on 4.9, the write reports the bytes it consumed. A refused
	 * item (malformed framing; content only in enforce mode) is dropped and
	 * logged, and lhd's transport retransmits what the chip did not ack;
	 * failing the whole write would make lhd resend frames already queued.
	 * Enforce mode keeps the explicit error.
	 */
	return refused && bbd_tl_filter_enforce ? -EPERM : done;
}

static unsigned int bcm_spi_do_poll(struct file *filp, poll_table *wait)
{
	struct bcm_spi_file *bf = filp->private_data;
	struct bcm_spi_priv *priv = bf->priv;
	struct circ_buf *rd_circ = &priv->read_buf;
	struct circ_buf *wr_circ = &priv->write_buf;
	unsigned int mask = 0;

	/* Sol R7 #2 (same pattern): register first, then check the session */
	poll_wait(filp, &priv->poll_wait, wait);

	/* Sol R4: a stale file of a retired session only reports an error */
	if (!crownlte_shub_s2_session_current(bf->sess))
		return POLLERR;

	if (CIRC_CNT(rd_circ->head, rd_circ->tail, BCM_SPI_READ_BUF_SIZE))
		mask |= POLLIN;

	/* Sol R2 #3: writable only if a write can make progress */
	if (bbd_tl_filter_room(priv->txf,
			       CIRC_SPACE(wr_circ->head, wr_circ->tail, BCM_SPI_WRITE_BUF_SIZE)))
		mask |= POLLOUT;

	return mask;
}

/*
 * R17 (Sol R16-S1): every ttyBCM file operation runs inside the hub-stack
 * teardown gate (crownlte_shub_s2.c), so the removal and the shutdown wait
 * for a read or write that already passed its checks (and may still queue
 * rx/tx work) before they destroy serial_wq, and refuse every later one.
 * An open is admitted only once the probe completed (bbd_init() included:
 * Sol R16-S3, a failed probe unwinds with no ttyBCM file ever opened).
 */
static int bcm_spi_open(struct inode *inode, struct file *filp)
{
	struct bcm_spi_priv *priv = container_of(filp->private_data, struct bcm_spi_priv, misc);
	int ret = -ENODEV;

	if (!crownlte_shub_gate_enter())
		return -ENODEV;
	if (smp_load_acquire(&priv->ready))
		ret = bcm_spi_do_open(inode, filp);
	crownlte_shub_gate_exit();
	return ret;
}

/* always runs (the session of a removed stack is retired: touches nothing) */
static int bcm_spi_release(struct inode *inode, struct file *filp)
{
	int ret;

	crownlte_shub_gate_hold();
	ret = bcm_spi_do_release(inode, filp);
	crownlte_shub_gate_exit();
	return ret;
}

static ssize_t bcm_spi_read(struct file *filp, char __user *buf, size_t size, loff_t *ppos)
{
	ssize_t ret;

	if (!crownlte_shub_gate_enter())
		return -ENODEV;
	ret = bcm_spi_do_read(filp, buf, size, ppos);
	crownlte_shub_gate_exit();
	return ret;
}

static ssize_t bcm_spi_write(struct file *filp, const char __user *buf, size_t size, loff_t *ppos)
{
	ssize_t ret;

	if (!crownlte_shub_gate_enter())
		return -ENODEV;
	ret = bcm_spi_do_write(filp, buf, size, ppos);
	crownlte_shub_gate_exit();
	return ret;
}

static unsigned int bcm_spi_poll(struct file *filp, poll_table *wait)
{
	unsigned int mask;

	if (!crownlte_shub_gate_enter())
		return POLLERR;
	mask = bcm_spi_do_poll(filp, wait);
	crownlte_shub_gate_exit();
	return mask;
}

static const struct file_operations bcm_spi_fops = {
	.owner		  =  THIS_MODULE,
	.open		   =  bcm_spi_open,
	.release		=  bcm_spi_release,
	.read		   =  bcm_spi_read,
	.write		  =  bcm_spi_write,
	.poll		   =  bcm_spi_poll,
};



//--------------------------------------------------------------
//
//			   Misc. functions
//
//--------------------------------------------------------------

/*
 * bcm4773_hello - wakeup chip by toggling mcu_req while monitoring mcu_resp to check if awake
 *
 */
static unsigned long init_time;
unsigned long bcm_clock_get_ms(void)
{
	unsigned long now = (unsigned long)ktime_to_ms(ktime_get_real());

	if (init_time == 0)
		init_time = now;

	return now - init_time;
}

static void wait1secDelay(unsigned int count)
{
	if (count <= 100)
		mdelay(1);
	else
		msleep(1);
}

static bool bcm477x_hello(struct bcm_spi_priv *priv)
{
	int count = 0; //, retries = 0;
#define MAX_RESP_CHECK_COUNT 100 // 100msec

	unsigned long start_time, delta;
	start_time = bcm_clock_get_ms();

	gpiod_set_value(priv->mcu_req, 1);
	while (!gpiod_get_value(priv->mcu_resp)) {
		if (count++ > MAX_RESP_CHECK_COUNT) {
			gpiod_set_value(priv->mcu_req, 0);
			pr_info("[SSPBBD] MCU_REQ_RESP timeout. MCU_RESP not responding to MCU_REQ\n");
			// #ifdef CONFIG_REG_IO
			//            bcm477x_data_dump(priv);
			// #endif
			return false;
		}

		wait1secDelay(count);

		/*if awake, done */
		if (gpiod_get_value(priv->mcu_resp))
			break;

		if (count % 20 == 0) {
			gpiod_set_value(priv->mcu_req, 0);
			mdelay(1);
			gpiod_set_value(priv->mcu_req, 1);
			mdelay(1);
		}
	}

	delta = bcm_clock_get_ms() - start_time;   

	if (count > 100)
		printk("[SSPBBD] hello consumed %lu = clock_get_ms() - start_time; msec", delta);

	return true;
}

/*
 * bcm4773_bye - set mcu_req low to let chip go to sleep
 *
 */
static void bcm477x_bye(struct bcm_spi_priv *priv)
{
	gpiod_set_value(priv->mcu_req, 0);
}

static void pk_log(char *dir, unsigned char *data, int len)
{
	char acB[960];
	char *p = acB;
	int  the_trans = len;
	int i, j, n;

	char ic = 'D';
	char xc = dir[0] == 'r' || dir[0] == 'w' ? 'x':'X';

	if (likely(!ssi_dbg))
		return;

	//FIXME: There is print issue. Printing 7 digits instead of 6 when clock is over 1000000. "% 1000000" added
	// E.g.
	//#999829D w 0x68,  1: A2
	//#999829D r 0x68, 34: 8D 00 01 52 5F B0 01 B0 00 8E 00 01 53 8B B0 01 B0 00 8F 00 01 54 61 B0 01 B0 00 90 00 01 55 B5
	//		 r		  B0 01
	//#1000001D w 0x68, 1: A1
	//#1000001D r 0x68, 1: 00
	n = len;
	p += snprintf(acB, sizeof(acB), "#%06ld%c %2s,	  %5d: ",
			bcm_clock_get_ms() % 1000000, ic, dir, n);

	for (i = 0, n = 32; i < len; i = j, n = 32) {
		for (j = i; j < (i + n) && j < len && the_trans != 0; j++, the_trans--)
			p += snprintf(p, sizeof(acB) - (p - acB), "%02X ", data[j]);

		pr_info("%s\n", acB);
		if (j < len) {
			p = acB;
			if (the_trans == 0) {
				dir[0] = xc;
				the_trans--;
			}
			p += snprintf(acB, sizeof(acB), "         %2s              ", dir);
		}
	}

	if (i == 0)
		pr_info("%s\n", acB);
}



//--------------------------------------------------------------
//
//			   SSI tx/rx functions
//
//--------------------------------------------------------------

static unsigned short bcm_ssi_get_len(unsigned char ctrl_byte, unsigned char *data)
{
	unsigned short len;
	if ( ctrl_byte & SSI_PCKT_2B_LENGTH ) {
		len = ((unsigned short)data[0] + ((unsigned short)data[1] << 8));
	} else {
		len = (unsigned short)data[0];
	}

	return len;
}

static void bcm_ssi_set_len(unsigned char ctrl_byte, unsigned char *data,unsigned short len)
{
	if ( ctrl_byte & SSI_PCKT_2B_LENGTH ) {
		data[0] = (unsigned char)(len & 0xff);
		data[1] = (unsigned char)((len >> 8)  & 0xff);
	} else {
		data[0] = (unsigned char)len;
	}
}

static void bcm_ssi_clr_len(unsigned char ctrl_byte, unsigned char *data)
{
	bcm_ssi_set_len(ctrl_byte, data,0);
}


/*
 * crownlte S2 hard guards G4/G5 (Documentation/crownlte/sensors-s2.md).
 * Every SSI frame goes through bcm_spi_sync(). A stream-mode frame (bit 7
 * of the control byte clear) is what lhd's /dev/ttyBCM bytes and the RX
 * polls become; the kernel builds its control byte, so userspace never
 * reaches debug mode. A debug-mode frame must be one of the shapes 4.9
 * sends, with the addresses 4.9 reads:
 *  - bcm_reg32Iread() of the HSI_CTRL / RNGDMA_RX / RNGDMA_TX / ADL_ABR
 *    blocks (8-byte command "AHB read of <addr>", 12-byte read frame);
 *  - RegRead() of HSI_ERROR_STATUS (3-byte command, 4-byte read frame);
 *  - bcm_hsi_error_status_clear(): the HSI_ERROR_STATUS write-1-to-clear.
 * Anything else is refused with a one-time WARN and never sent.
 */
static bool bcm_ssi_dbg_addr_ok(u32 addr)
{
	static const u32 bases[] = {
		HSI_CTRL, HSI_RNGDMA_RX_BASE_ADDR,
		HSI_RNGDMA_TX_BASE_ADDR, HSI_ADL_ABR_CONTROL,
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(bases); i++)
		if (addr >= bases[i] && addr < bases[i] + 16 && !(addr & 3))
			return true;
	return false;
}

static bool bcm_ssi_frame_ok(const u8 *tx, int len)
{
	if (len < 1 || len > MAX_SPI_FRAME_LEN)
		return false;
	if (!(tx[0] & SSI_MODE_DEBUG))
		return true;	/* stream mode, control byte set by this driver */

	switch (len) {
	case 8:		/* bcm_reg32Iread() command: AHB read of addr */
		return tx[0] == 0x80 && tx[1] == 0x24 && tx[2] == 5 &&
		       bcm_ssi_dbg_addr_ok(get_unaligned_le32(&tx[3])) &&
		       tx[7] == 0x02;
	case 12:	/* bcm_reg32Iread() read frame */
		return tx[0] == 0xa0 && !memchr_inv(&tx[1], 0, 11);
	case 3:		/* RegRead(HSI_ERROR_STATUS) command */
		return tx[0] == 0x80 && tx[1] == (0x80 | HSI_ERROR_STATUS) &&
		       tx[2] == 1;
	case 4:		/* RegRead() read frame, or the W1C */
		if (tx[0] == 0xa0)
			return !memchr_inv(&tx[1], 0, 3);
		return tx[0] == 0x80 && tx[1] == HSI_ERROR_STATUS && tx[2] == 1 &&
		       tx[3] == HSI_ERROR_STATUS_ALL_ERRORS;
	}
	return false;
}

int bcm_spi_sync(struct bcm_spi_priv *priv, void *tx_buf, void *rx_buf, int len, int bits_per_word)
{
	struct spi_message msg;
	struct spi_transfer xfer;
	int ret;

	lockdep_assert_held(&priv->xfer_lock);
	if (WARN_ON_ONCE(!bcm_ssi_frame_ok(tx_buf, len))) {
		priv->frames_refused++;
		pr_err("[SSPBBD]: SSI frame refused by the S2 allowlist (len %d, %*ph)\n",
		       len, min(len, 16), tx_buf);
		return -EPERM;
	}

	/* Init */
	spi_message_init(&msg);
	memset(&xfer, 0, sizeof(xfer));
	spi_message_add_tail(&xfer, &msg);

	/* Setup */
	msg.spi = priv->spi;
	xfer.len = len;
	xfer.tx_buf = tx_buf;
	xfer.rx_buf = rx_buf;

	/* Sync */
	pk_log("w", (unsigned char *)xfer.tx_buf, len);
	ret = spi_sync(msg.spi, &msg);
	pk_log("r", (unsigned char *)xfer.rx_buf, len);

	if (ret)
		pr_err("[SSPBBD} spi_sync error, return=%d\n", ret);

	return ret;
}


static int bcm_ssi_tx(struct bcm_spi_priv *priv, int length)
{
	struct bcm_ssi_tx_frame *tx = priv->tx_buf;
	struct bcm_ssi_rx_frame *rx = priv->rx_buf;
	struct bcm_spi_strm_protocol *strm = &priv->tx_strm;
	int bits_per_word = (length >= 255) ? CONFIG_SPI_DMA_BITS_PER_WORD : 8;
	int ret , n;
	unsigned short Mwrite, Bwritten = 0;
	unsigned short bytes_to_write = (unsigned short)length;
	unsigned short bytes_written = 0;
	unsigned short Nread = 0;  // for Full Duplex only
	int retry_ctr = ssi_fc;
	int ssi_tx_fc_retries_copy = ssi_tx_fc_retries;
	unsigned short frame_data_size = strm->frame_len - strm->ctrl_len;

    (void)bytes_written;    // To get rid of warnings

	//pr_info("[SSPBBD] %s ++ (%d bytes) @ %s\n", __func__, bytes_to_write,strm->ctrl_byte & SSI_FLOW_CONTROL_ENABLED ? "FC" : "");

	Mwrite = bytes_to_write;

	do {
		tx->cmd = strm->ctrl_byte;  // SSI_WRITE_HD etc.

		bytes_to_write = max(Mwrite,Nread);

		// -- if ( (strm->ctrl_byte & SSI_FLOW_CONTROL_ENABLED) || (strm->ctrl_byte & SSI_MODE_FULL_DUPLEX)  )
		if ( strm->pckt_len !=0 ) {
			bcm_ssi_set_len(strm->ctrl_byte, tx->data,Mwrite);
		}

		if ( strm->fc_len !=0 ) {
			bcm_ssi_clr_len(strm->ctrl_byte, tx->data + bytes_to_write + strm->pckt_len );  // Clear fc field. Just for debug and understanding SPI Streaming protocol in dump
		}

		ret = bcm_spi_sync(priv, tx, rx, bytes_to_write + strm->ctrl_len, bits_per_word);  // ctrl_len is for tx len + fc

		if ( ret ) {
			ssi_tx_fail++;
			break;   // TODO: failure, operation should gets 0 to continue
		}

		// Condition was added after Jun Lu's code review
		if (strm->pckt_len != 0) {
			unsigned short m_write = bcm_ssi_get_len(strm->ctrl_byte, tx->data);  // Just for understanding SPI Streaming Protocol
			if (m_write > frame_data_size ) {                                     // The h/w malfunctioned ?  
				pr_err("[SSPBBD]: %s @ TX Mwrite %d is h/w overflowed of frame %d...Fail\n", __func__,m_write,frame_data_size);
			}
		}

		if ( strm->ctrl_byte & SSI_MODE_FULL_DUPLEX  ) {
			unsigned char *data_p = rx->data + strm->pckt_len;
			Nread = bcm_ssi_get_len(strm->ctrl_byte, rx->data);
			if ( Nread > frame_data_size ) {
				pr_err("[SSPBBD]: %s @ FD Nread %d is h/w overflowed of frame %d...Fail\n", __func__,Nread,frame_data_size);
				Nread = frame_data_size;
			}

			if ( Mwrite < Nread ) {
				/* Call BBD */
				bbd_parse_asic_data(data_p, Mwrite, NULL, priv);  // 1/2 bytes for len
				Nread -= Mwrite;
				bytes_to_write -= Mwrite;
				data_p += (Mwrite + strm->fc_len);
#ifdef CONFIG_TRANSFER_STAT
				bcm_ssi_calc_trans_stat(&priv->trans_stat[1],Mwrite);
#endif
			} else {
				bytes_to_write = Nread;                             // No data available next time  
				Nread = 0;                                           
			}

			/* Call BBD */
			if ( bytes_to_write != 0 ) {
				bbd_parse_asic_data(data_p, bytes_to_write, NULL, priv);  // 1/2 bytes for len
#ifdef CONFIG_TRANSFER_STAT
				bcm_ssi_calc_trans_stat(&priv->trans_stat[1],bytes_to_write);
#endif
			}
		}

		// -- if ( strm->ctrl_byte & SSI_FLOW_CONTROL_ENABLED )
		if ( strm->fc_len != 0 ) {
			Bwritten = bcm_ssi_get_len(strm->ctrl_byte, &rx->data[strm->pckt_len + Mwrite]);

			if ( g_bcm_debug_fc || Mwrite != Bwritten ) {
				// ++ Calculate fc retries
                if ( Mwrite != Bwritten ) {
				    ssi_tx_fc_retries++;
                }
				pr_err("[SSPBBD]: %s @ FC Bwritten %d of %d...%s retries %d\n", __func__,Bwritten,Mwrite,Mwrite == Bwritten ? "Ok":"Fail",ssi_tx_fc_retries);
				if ( Mwrite < Bwritten ) {
					// ++ Calculate fc write fatal errors
					ssi_tx_fc_retry_errors++;
					pr_err("[SSPBBD]: %s @ FC error %d\n", __func__, ssi_tx_fc_retry_errors);
					break;
				}
			}
			n = (int)(Mwrite - Bwritten);
            bytes_written += Bwritten;

			if ( n==0 )
				break;  // we're done! (all bytes written)

			Mwrite  -= Bwritten;
			// TODO:  Special function should be used for copying non written bytes when FD will be implemented
			//        because FD & FC is more complicated
			// bcm_ssi_copy_data(strm, tx->data + strm->pckt_len, &tx->data[Bwritten], bytes_to_write);
			memcpy(tx->data + strm->pckt_len, tx->data + strm->pckt_len + Bwritten, Mwrite);
		} else {
			bytes_written += bytes_to_write;
		}
	} while (--retry_ctr > 0);

#ifdef CONFIG_TRANSFER_STAT
	bcm_ssi_calc_trans_stat(&priv->trans_stat[0],bytes_written);
#endif

	//pr_info("[SSPBBD] %s -- ret %d\n", __func__,ret);
	bcm_ssi_chk_pzc(priv, rx->status, ssi_dbg_pzc || (ssi_tx_fc_retries > ssi_tx_fc_retries_copy));

	return ret;
}

static size_t free_space_in_bbd(struct bcm_spi_priv *priv)
{
	struct circ_buf *rd_circ = &priv->read_buf;
	return  CIRC_SPACE(rd_circ->head, rd_circ->tail, BCM_SPI_READ_BUF_SIZE);
}

int bcm_ssi_rx(struct bcm_spi_priv *priv, size_t *length)
{
	struct bcm_ssi_tx_frame *tx = priv->tx_buf;
	struct bcm_ssi_rx_frame *rx = priv->rx_buf;
	struct bcm_spi_strm_protocol *strm = &priv->rx_strm;
	unsigned short ctrl_len = strm->pckt_len+1;  // +1 for rx status
	unsigned short payload_len;
	unsigned short free_space;

	// pr_info("[SSPBBD]: %s ++\n", __func__);

	// TODO:: Check 1B or 2B mode
	// memset(tx, 0, MAX_SPI_FRAME_LEN);

	bcm_ssi_clr_len(strm->ctrl_byte, tx->data);      // tx and rx ctrl_byte(s) are same
	tx->cmd = strm->ctrl_byte;                       // SSI_READ_HD etc.
	rx->status = 0;

	if (bcm_spi_sync(priv, tx, rx, ctrl_len, 8))
		return -1;

	payload_len = bcm_ssi_get_len(strm->ctrl_byte, rx->data);

	free_space = (unsigned short) free_space_in_bbd(priv);
	if (free_space < payload_len) {
        pr_info("[SSPBBD]: %s @ not enough rx ring buffer(%d, %d). \n",
				__func__, free_space, payload_len);
		if (free_space == 0)
			return -2;
		payload_len = min(payload_len, free_space);
	}

	//pr_info("[SSPBBD]: %s ++, len %u\n", __func__,payload_len);
	if (payload_len == 0) {
		payload_len = MIN_SPI_FRAME_LEN;  // Needn't to use MAX_SPI_FRAME_LEN because don't know how many bytes is ready to really read
        pr_err("[SSPBBD]: %s @ RX length is still read to 0. Set %d\n", __func__, payload_len);
	}

	/* TODO: limit max payload to 254 because of exynos3 bug */
	{
		*length = min((unsigned short)(strm->frame_len-ctrl_len), payload_len);  // MAX_SPI_FRAME_LEN
		memset(tx->data, 0, *length + ctrl_len - 1);   // -1 for rx status

		if (bcm_spi_sync(priv, tx, rx, *length+ctrl_len, 8))
			return -1;
	}

	payload_len = bcm_ssi_get_len(strm->ctrl_byte, rx->data);
	if (payload_len < *length) {
		*length = payload_len;
	}

#ifdef DEBUG_1HZ_STAT
	bbd_update_stat(STAT_RX_SSI, *length);
#endif

#ifdef CONFIG_TRANSFER_STAT
	bcm_ssi_calc_trans_stat(&priv->trans_stat[1],*length);
#endif

	return 0;
}

void bcm_on_packet_received(void *_priv, unsigned char *data, unsigned int size)
{
	struct bcm_spi_priv *priv = (struct bcm_spi_priv *)_priv;
	struct circ_buf *rd_circ = &priv->read_buf;
	size_t written = 0, avail = size;

	//pr_info("[SSPBBD]: %s ++\n", __func__);
	/* Copy into circ buffer */
	mutex_lock(&priv->rlock);
	do {
		size_t space_to_end = CIRC_SPACE_TO_END(rd_circ->head, rd_circ->tail, BCM_SPI_READ_BUF_SIZE);
		size_t copied = min(space_to_end, avail);

		memcpy((void *) rd_circ->buf + rd_circ->head, data + written, copied);
		avail -= copied;
		written += copied;
		rd_circ->head = (rd_circ->head + copied) & (BCM_SPI_READ_BUF_SIZE - 1);
	} while (avail > 0 && CIRC_SPACE(rd_circ->head, rd_circ->tail, BCM_SPI_READ_BUF_SIZE));

	priv->packet_received+=size;
	mutex_unlock(&priv->rlock);
	wake_up(&priv->poll_wait);

	if (avail > 0)
		pr_err("[SSPBBD]: input overrun error by %zd bytes!\n", avail);

	//pr_info("[SSPBBD]: %s received -- (%d bytes)\n", __func__, size);
}

static void bcm_rxtx_work_func(struct work_struct *work)
{
#ifdef DEBUG_1HZ_STAT
	u64 ts_rx_start = 0;
	u64 ts_rx_end = 0;
#endif
	struct bcm_rxtx_work *bcm_work = (struct bcm_rxtx_work *)work;
	struct bcm_spi_priv *priv = bcm_work->priv;
	struct circ_buf *wr_circ = &priv->write_buf;
	struct bcm_spi_strm_protocol *strm = &priv->tx_strm;
	unsigned short rx_pckt_len = priv->rx_strm.pckt_len;
	unsigned int passes = 0;
	bool stalled = atomic_read(&priv->rx_stalled), more = false;

	/* crownlte S2 (Sol R1 #2): all SSI transactions of this pass under xfer_lock */
	mutex_lock(&priv->xfer_lock);
	if (!priv->busy) {	/* closed meanwhile: nothing to do */
		mutex_unlock(&priv->xfer_lock);
		return;
	}
	if (!bcm477x_hello(priv)) {
		mutex_unlock(&priv->xfer_lock);
		pr_err("[SSPBBD]: %s[%s] timeout!!\n", __func__,
				bcm_work->type == WORK_TYPE_RX ? "RX WORK" : "TX WORK");
		bcm4773_debug_info();
		bbd_mcu_reset(true);
		return;
	}

	do {
		int    ret = 0;
		size_t avail = 0;

		/*
		 * Sol R5 #1: leave between bounded transactions when the session is
		 * closed or retired (busy cleared before cancel_work_sync()), and
		 * after BCM_WORK_MAX_PASSES passes (requeued below).
		 */
		if (!READ_ONCE(priv->busy))
			break;
		if (++passes > BCM_WORK_MAX_PASSES) {
			more = true;
			break;
		}

		/* Read first (not while lhd's read ring is full) */
		ret = stalled ? 0 : gpiod_get_value(priv->host_req);

		//pr_info("[SSPBBD] %s - host_req %d\n", __func__,ret);
		if ( ret ) {
#ifdef DEBUG_1HZ_STAT
			struct timespec ts;
			if (stat1hz.ts_irq) {
				ts = ktime_to_timespec(ktime_get_boottime());
				ts_rx_start = ts.tv_sec * 1000000000ULL
					+ ts.tv_nsec;
			}
#endif
			/* Receive SSI frame */
			ret = bcm_ssi_rx(priv, &avail);
			if (ret == 0) {
#ifdef DEBUG_1HZ_STAT
			bbd_update_stat(STAT_RX_SSI, avail);
			if (ts_rx_start && !gpiod_get_value(priv->host_req)) {
				ts = ktime_to_timespec(ktime_get_boottime());
				ts_rx_end = ts.tv_sec * 1000000000ULL
					+ ts.tv_nsec;
			}
#endif
				/* Call BBD */
				bbd_parse_asic_data(priv->rx_buf->data + rx_pckt_len, avail, NULL, priv);  // 1/2 bytes for len
			} else if (ret == -1) {
				break;
			} else if (ret == -2) {
				/*
				 * Sol R5 #1: lhd's read ring is full: pause RX until
				 * bcm_spi_read() makes room. Recheck after publishing
				 * the flag (pairs with the xchg there), so a read that
				 * emptied the ring just before cannot be missed.
				 */
				atomic_set(&priv->rx_stalled, 1);
				smp_mb__after_atomic();
				if (free_space_in_bbd(priv))
					atomic_set(&priv->rx_stalled, 0);
				else
					stalled = true;
			}
		}

		/* Next, write */
		avail = CIRC_CNT(wr_circ->head, wr_circ->tail, BCM_SPI_WRITE_BUF_SIZE);
		if ( avail ) {
			size_t written=0;

			mutex_lock(&priv->wlock);
			/* For big packet, we should align xfer size to DMA word size and burst size.
			 * That is, SSI payload + one byte command should be multiple of (DMA word size * burst size)
			 */

			if (avail > (strm->frame_len - strm->ctrl_len) )
				avail = strm->frame_len - strm->ctrl_len;

			written = 0; ret = 0;

			// SWGNSSGLL-15521 : Sometimes LHD does not write data because the following code blocks sending data to MCU
			//                   Code is commented out because 'g_rx_buffer_avail_bytes'(PZC) is calculated in bcm_ssi_tx() 
			//                   inside loop in work queue (bcm_rxtx_work_func) below this code.
			//                   It means 'g_rx_buffer_avail_bytes' doesn't reflect real available bytes in RX DMA RING buffer when work queue will be restarted 
			//                   because MCU is working independently from host. 
			//                   The 'g_rx_buffer_avail_bytes' can be tested inside bcm_ssi_tx but it may not guarantee correct condition also.            
			if (strm->fc_len !=0  && avail > g_rx_buffer_avail_bytes ) {
				ssi_tx_fc_retry_delays++;
				pr_info("[SSPBBD] %s - PZC delay %d, wr CIRC_CNT %lu, avail %lu \n",
						__func__, ssi_tx_fc_retry_delays, avail, g_rx_buffer_avail_bytes);
				mdelay(1);
			}

			/* Copy from wr_circ the data */
			while (avail>0) {
				size_t cnt_to_end = CIRC_CNT_TO_END(wr_circ->head, wr_circ->tail, BCM_SPI_WRITE_BUF_SIZE);
				size_t copied = min(cnt_to_end, avail);

				memcpy(priv->tx_buf->data + strm->pckt_len + written, wr_circ->buf + wr_circ->tail, copied);
				avail -= copied;
				written += copied;
				wr_circ->tail = (wr_circ->tail + copied) & (BCM_SPI_WRITE_BUF_SIZE-1);
			} //  while (avail>0);

			/* Transmit SSI frame */
			if ( written )
				ret = bcm_ssi_tx(priv, written);
			mutex_unlock(&priv->wlock);

			if (ret)
				break;

			wake_up(&priv->poll_wait);
#ifdef DEBUG_1HZ_STAT
			bbd_update_stat(STAT_TX_SSI, written);
#endif
		}

	} while ((!stalled && gpiod_get_value(priv->host_req)) ||
		 CIRC_CNT(wr_circ->head, wr_circ->tail, BCM_SPI_WRITE_BUF_SIZE));

	bcm477x_bye(priv);
	mutex_unlock(&priv->xfer_lock);

	/* Sol R5 #1: bounded pass; continue in a new work item while open */
	if (more && READ_ONCE(priv->busy) && !atomic_read(&priv->suspending)) {
		queue_work(priv->serial_wq, work);
		return;
	}

	/* Enable irq */
	{
		unsigned long int flags;

		spin_lock_irqsave(&priv->irq_lock, flags);

		/*
		 * we dont' want to enable irq when going to suspending, or closed;
		 * Sol R5 #1: nor while RX is paused (a level-high HOST_REQ would
		 * only re-fire), bcm_spi_read() resumes it
		 */
		if (!atomic_read(&priv->suspending) && priv->busy && !stalled)
			if (!atomic_xchg(&priv->irq_enabled, 1))
				enable_irq(priv->spi->irq);

		spin_unlock_irqrestore(&priv->irq_lock, flags);
	}

#ifdef DEBUG_1HZ_STAT
	if (stat1hz.ts_irq && ts_rx_start && ts_rx_end) {
		u64 lat = ts_rx_start - stat1hz.ts_irq;
		u64 dur = ts_rx_end - ts_rx_start;

		stat1hz.min_rx_lat = (lat < stat1hz.min_rx_lat) ?
			lat : stat1hz.min_rx_lat;
		stat1hz.max_rx_lat = (lat > stat1hz.max_rx_lat) ?
			lat : stat1hz.max_rx_lat;
		stat1hz.min_rx_dur = (dur < stat1hz.min_rx_dur) ?
			dur : stat1hz.min_rx_dur;
		stat1hz.max_rx_dur = (dur > stat1hz.max_rx_dur) ?
			dur : stat1hz.max_rx_dur;
		stat1hz.ts_irq = 0;
	}
#endif
}


//--------------------------------------------------------------
//
//			   IRQ Handler
//
//--------------------------------------------------------------
static irqreturn_t bcm_irq_handler(int irq, void *pdata)
{
	struct bcm_spi_priv *priv = (struct bcm_spi_priv *) pdata;

	if (!gpiod_get_value(priv->host_req))
		return IRQ_HANDLED;
#ifdef DEBUG_1HZ_STAT
	{
		struct timespec ts;

		ts = ktime_to_timespec(ktime_get_boottime());
		stat1hz.ts_irq = ts.tv_sec * 1000000000ULL + ts.tv_nsec;
	}
#endif
	/* Disable irq */
	spin_lock(&priv->irq_lock);
	if (atomic_xchg(&priv->irq_enabled, 0))
		disable_irq_nosync(priv->spi->irq);

	/*
	 * we don't want to queue work in suspending and shutdown. R17 (Sol
	 * R16-S1): the hand-off happens under irq_lock; the removal and the
	 * shutdown set dead under it (then sync the IRQ) before serial_wq goes.
	 */
	if (!priv->dead && !atomic_read(&priv->suspending))
		queue_work(priv->serial_wq, (struct work_struct *)&priv->rx_work);
	else if (!priv->dead && READ_ONCE(priv->irq_wake))
		/*
		 * S3: the hub has data while the AP suspends and HOST_REQ is
		 * lhd's wake source: abort the suspend (or end s2idle); the
		 * resume re-enables the IRQ and the level-high HOST_REQ fires
		 * again. 4.9 relied on the PMU EINT wake alone.
		 */
		pm_system_wakeup();
	spin_unlock(&priv->irq_lock);

	return IRQ_HANDLED;
}


//--------------------------------------------------------------
//
//			   SPI driver operations
//
//--------------------------------------------------------------
//static int bcm_spi_suspend(struct spi_device *spi, pm_message_t state)
static int bcm_spi_suspend(struct device *dev)
{
	struct spi_device *spi = to_spi_device(dev);
	struct bcm_spi_priv *priv = (struct bcm_spi_priv *)spi_get_drvdata(spi);
	unsigned long int flags;

	pr_info("[SSPBBD]: %s ++\n", __func__);

	atomic_set(&priv->suspending, 1);

	/* Disable irq */
	spin_lock_irqsave(&priv->irq_lock, flags);
	if (atomic_xchg(&priv->irq_enabled, 0))
		disable_irq_nosync(spi->irq);

	spin_unlock_irqrestore(&priv->irq_lock, flags);

	if (priv->serial_wq)
		flush_workqueue(priv->serial_wq);

	/*
	 * S3 (sensors-s3.md, HOST_REQ wake): while lhd holds ttyBCM, HOST_REQ
	 * is wake-enabled (bcm_spi_open()). Leave it enabled through the
	 * sleep so the IRQ core arms it (s2idle) and the EINT keeps its PMU
	 * wake bit live; the handler queues nothing while suspending, it
	 * disables the IRQ again and aborts the suspend. Not while RX is
	 * paused on a full ring (lhd is not reading; it would only re-fire).
	 */
	spin_lock_irqsave(&priv->irq_lock, flags);
	if (READ_ONCE(priv->irq_wake) && priv->busy && !priv->dead &&
	    !atomic_read(&priv->rx_stalled) &&
	    !atomic_xchg(&priv->irq_enabled, 1))
		enable_irq(spi->irq);
	spin_unlock_irqrestore(&priv->irq_lock, flags);

    ssi_pm_semaphore++;
	pr_info("[SSPBBD]: %s --\n", __func__);
	return 0;
}

//static int bcm_spi_resume(struct spi_device *spi)
static int bcm_spi_resume(struct device *dev)
{
	struct spi_device *spi = to_spi_device(dev);
	struct bcm_spi_priv *priv = (struct bcm_spi_priv *)spi_get_drvdata(spi);
	unsigned long int flags;

	pr_info("[SSPBBD]: %s ++ \n", __func__);
	atomic_set(&priv->suspending, 0);

	/* Enable irq (crownlte: only while /dev/ttyBCM is open) */
	spin_lock_irqsave(&priv->irq_lock, flags);
	if (priv->busy && !atomic_xchg(&priv->irq_enabled, 1))
		enable_irq(spi->irq);

	spin_unlock_irqrestore(&priv->irq_lock, flags);

    ssi_pm_semaphore--;
	pr_info("[SSPBBD]: %s -- \n", __func__);
	return 0;
}

static void bcm_spi_shutdown(struct spi_device *spi)
{
	struct bcm_spi_priv *priv = (struct bcm_spi_priv *) spi_get_drvdata(spi);
	unsigned long int flags;

	pr_info("[SSPBBD]: %s ++\n", __func__);

#if CONFIG_MEM_CORRUPT_CHECK
     bcm_ssi_check_mem_corruption(priv);
#endif    
    
#ifdef CONFIG_TRANSFER_STAT
	bcm_ssi_print_trans_stat(priv);
#endif

	/*
	 * R17 (Sol R16-S1): serial_wq is destroyed below while lhd may still
	 * run. Close the teardown gate first (waits for every admitted ttyBCM
	 * or BBD operation, refuses every later one), then stop the IRQ
	 * hand-off under irq_lock and the worker's re-queueing (busy).
	 */
	crownlte_shub_gate_close();
	atomic_set(&priv->suspending, 1);

	/* Disable irq */
	spin_lock_irqsave(&priv->irq_lock, flags);
	priv->dead = true;
	priv->busy = false;
	if (atomic_xchg(&priv->irq_enabled, 0))
		disable_irq_nosync(spi->irq);

	spin_unlock_irqrestore(&priv->irq_lock, flags);
	synchronize_irq(spi->irq);

	pr_info("[SSPBBD]: %s **\n", __func__);

	if (priv->serial_wq) {
		// SWGNSSAND-1735 : flush_workqueue(priv->serial_wq);
		cancel_work_sync((struct work_struct *)&priv->tx_work);
		destroy_workqueue(priv->serial_wq);
		priv->serial_wq = NULL;
	}
	crownlte_shub_gate_close_done();

	pr_info("[SSPBBD]: %s --\n", __func__);
}

static int bcm_spi_probe(struct spi_device *spi)
{
	struct gpio_desc *host_req, *mcu_req, *mcu_resp;
	struct bcm_spi_priv *priv;
	int ret, err = -ENODEV;

	if (!spi->dev.of_node) {
		pr_err("[SSPBBD]: Failed to find of_node\n");
		return -ENODEV;
	}

	/*
	 * crownlte: the hub glue needs GPS_PWR_EN (gps driver) and the sealed
	 * ACPM write policy (s2mps18-acpm); wait for both before touching the bus.
	 */
	ret = crownlte_shub_s2_deps_ready(&spi->dev);
	if (ret)
		return ret;

	/* crownlte: SW_CONF = SPI and the USI out of reset, else no bus access */
	ret = crownlte_shub_s2_bus_check(&spi->dev);
	if (ret)
		return ret;

	/* 4.9: MCU_REQ output 0, MCU_RESP input, HOST_REQ (gpa1-7) level IRQ */
	/* as is: the pin keeps its EINT function, request_irq() relies on it */
	host_req = devm_gpiod_get(&spi->dev, "ssp-host-req", GPIOD_ASIS);
	mcu_req = devm_gpiod_get(&spi->dev, "ssp-mcu-req", GPIOD_OUT_LOW);
	mcu_resp = devm_gpiod_get(&spi->dev, "ssp-mcu-resp", GPIOD_IN);
	if (IS_ERR(host_req) || IS_ERR(mcu_req) || IS_ERR(mcu_resp)) {
		ret = IS_ERR(host_req) ? PTR_ERR(host_req) :
		      IS_ERR(mcu_req) ? PTR_ERR(mcu_req) : PTR_ERR(mcu_resp);
		return dev_err_probe(&spi->dev, ret, "[SSPBBD]: hub GPIOs\n");
	}

	/* Check IRQ# */
	spi->irq = gpiod_to_irq(host_req);
	if (spi->irq < 0) {
		pr_err("[SSPBBD]: irq=%d for host_req not correct\n", spi->irq);
		return spi->irq;
	}

	/* Alloc everything */
	priv = kzalloc(sizeof(*priv), GFP_KERNEL);
	if (!priv) {
		pr_err("[SSPBBD]: Failed to allocate memory for the BCM SPI driver\n");
		goto err_exit;
	}

	priv->spi = spi;

	priv->tx_buf = kmalloc(sizeof(struct bcm_ssi_tx_frame), GFP_KERNEL);
	priv->rx_buf = kmalloc(sizeof(struct bcm_ssi_rx_frame), GFP_KERNEL);
	if (!priv->tx_buf || !priv->rx_buf) {
		pr_err("[SSPBBD]: Failed to allocate xfer buffer. tx_buf=%pK, rx_buf=%pK\n",
				priv->tx_buf, priv->rx_buf);
		goto free_mem;
	}
    
#if CONFIG_MEM_CORRUPT_CHECK    
    priv->chk_mem_frame_1 = kmalloc(CONFIG_MEM_CORRUPT_CHECK, GFP_KERNEL);
    priv->chk_mem_frame_2 = kmalloc(CONFIG_MEM_CORRUPT_CHECK, GFP_KERNEL);
    priv->chk_mem_frame_3 = kmalloc(CONFIG_MEM_CORRUPT_CHECK, GFP_KERNEL);
	if (!priv->chk_mem_frame_1 || !priv->chk_mem_frame_2 || !priv->chk_mem_frame_3) {
		pr_err("[SSPBBD]: Failed to allocate xfer buffer. chk_mem_frame_1=%pK, chk_mem_frame_2=%pK, chk_mem_frame_3=%pK\n",
				priv->chk_mem_frame_1, priv->chk_mem_frame_2, priv->chk_mem_frame_3);
		goto free_mem;
	}
	bcm_ssi_clear_mem_corruption(priv);
#endif    

	priv->txf = bbd_tl_filter_alloc();
	priv->wbounce = kmalloc(BCM_TX_CHUNK, GFP_KERNEL);
	priv->wout = kmalloc(BCM_TX_CHUNK + bbd_tl_filter_max_pending(), GFP_KERNEL);
	if (!priv->txf || !priv->wbounce || !priv->wout) {
		pr_err("[SSPBBD]: Failed to allocate the TX policy buffers\n");
		goto free_mem;
	}

	priv->serial_wq = alloc_workqueue("bcm477x_wq", WQ_HIGHPRI|WQ_UNBOUND|WQ_MEM_RECLAIM, 1);
	if (!priv->serial_wq) {
		pr_err("[SSPBBD]: Failed to allocate workqueue\n");
		goto free_mem;
	}

	/*
	 * crownlte S2 (Sol R1 #4): every field the IRQ handler, the worker and
	 * the file operations use is initialised before the IRQ is requested
	 * and before /dev/ttyBCM exists.
	 */
	/* Init - gpios */
	priv->host_req = host_req;
	priv->mcu_req  = mcu_req;
	priv->mcu_resp = mcu_resp;

	/* Init - miscdev stuff */
	init_waitqueue_head(&priv->poll_wait);
	priv->read_buf.buf = priv->_read_buf;
	priv->write_buf.buf = priv->_write_buf;
	mutex_init(&priv->rlock);
	mutex_init(&priv->wlock);
	mutex_init(&priv->xfer_lock);
	priv->busy = false;
	priv->open_bit = 0;

	/* Init - work */
	INIT_WORK((struct work_struct *)&priv->rx_work, bcm_rxtx_work_func);
	priv->rx_work.type = WORK_TYPE_RX;
	priv->rx_work.priv = priv;
	INIT_WORK((struct work_struct *)&priv->tx_work, bcm_rxtx_work_func);
	priv->tx_work.type = WORK_TYPE_TX;
	priv->tx_work.priv = priv;
	/* Init - irq stuff */
	spin_lock_init(&priv->irq_lock);
	atomic_set(&priv->irq_enabled, 0);
	atomic_set(&priv->suspending, 0);
	atomic_set(&priv->rx_stalled, 0);

	/* Init - etc */
	wake_lock_init(&priv->bcm_wake_lock, WAKE_LOCK_SUSPEND, "bcm_spi_wake_lock");

	/* Set driver data */
	spi_set_drvdata(spi, priv);
	g_bcm_gps = priv;

	/* Request IRQ: not enabled until a trusted open completed its init */
	ret = request_irq(spi->irq, bcm_irq_handler, IRQF_TRIGGER_HIGH | IRQF_NO_AUTOEN,
			  "ttyBCM", priv);
	if (ret) {
		pr_err("[SSPBBD]: Failed to register BCM477x SPI TTY IRQ %d.\n", spi->irq);
		goto free_wq;
	}

	/* Register misc device, last: an open now sees complete state */
	priv->misc.minor = MISC_DYNAMIC_MINOR;
	priv->misc.name = "ttyBCM";
	priv->misc.fops = &bcm_spi_fops;

	ret = misc_register(&priv->misc);
	if (ret) {
		pr_err("[SSPBBD]: Failed to register bcm_gps_spi's misc dev. err=%d\n", ret);
		goto free_irq;
	}

	/*
	 * Init BBD & SSP. R17 (Sol R16-S3): ttyBCM opens are refused until it
	 * succeeded (priv->ready), so a failure unwinds everything with no
	 * ttyBCM file ever opened (misc_deregister() waits for an open in
	 * progress: misc_open() holds misc_mtx) and the error propagates; the
	 * BBD side made itself retryable (bbd_init()), so a later probe can
	 * succeed.
	 */
	ret = bbd_init(&spi->dev);
	if (ret) {
		pr_err("[SSPBBD]: bbd_init failed %d: probe failed and unwound (retryable)\n",
		       ret);
		misc_deregister(&priv->misc);
		err = ret;
		goto free_irq;
	}
	smp_store_release(&priv->ready, true);
	pr_notice("[SSPBBD]: Probe OK. irq=%d, priv=0x%pK\n", spi->irq, priv);

	return 0;

free_irq:
	free_irq(spi->irq, priv);
free_wq:
	g_bcm_gps = NULL;
	spi_set_drvdata(spi, NULL);
	wake_lock_destroy(&priv->bcm_wake_lock);
	if (priv->serial_wq)
		destroy_workqueue(priv->serial_wq);
free_mem:
	bbd_tl_filter_free(priv->txf);
	kfree(priv->wbounce);
	kfree(priv->wout);
	kfree(priv->tx_buf);
	kfree(priv->rx_buf);
	kfree(priv);
err_exit:
	return err;
}


static void bcm_spi_remove(struct spi_device *spi)
{
	struct bcm_spi_priv *priv = (struct bcm_spi_priv *)spi_get_drvdata(spi);
	unsigned long int flags;

	pr_notice("[SSPBBD]:  %s : called\n", __func__);

	/*
	 * R16 (Sol R15-S1): terminal removal. 1. no new hub session and the
	 * current one retired while the transport still exists (its files turn
	 * stale: their I/O is refused and their release touches nothing);
	 * 2. no new ttyBCM open, RX/TX stopped; 3. every BBD/SSP timer and work
	 * stopped (bbd_teardown()).
	 * R17 (Sol R16): no new ttyBCM open first (misc_deregister() takes
	 * misc_mtx, under which misc_open() calls our open, which takes the
	 * gate: so before the gate, never under it). Then the teardown gate is
	 * closed: every admitted ttyBCM/BBD file operation and store (which may
	 * still queue work, take a wakelock or arm a timer) has returned, every
	 * later one is refused; it stays held until the end.
	 */
	misc_deregister(&priv->misc);
	crownlte_shub_gate_close();
	crownlte_shub_s2_teardown();

	atomic_set(&priv->suspending, 1);

	/* Disable irq; R17: dead under irq_lock ends the HOST_REQ hand-off */
	spin_lock_irqsave(&priv->irq_lock, flags);
	priv->dead = true;
	priv->busy = false;
	if (atomic_xchg(&priv->irq_enabled, 0))
		disable_irq_nosync(spi->irq);

	spin_unlock_irqrestore(&priv->irq_lock, flags);
	synchronize_irq(spi->irq);

	/* Flush work */
	if (priv->serial_wq) {
		flush_workqueue(priv->serial_wq);
		destroy_workqueue(priv->serial_wq);
		priv->serial_wq = NULL;
	}

	g_bcm_gps = NULL;
	bbd_teardown("ttyBCM removed");	/* R17: releases the BBD wakelocks too */

	/*
	 * R16: priv (and its buffers) is kept, not freed: a stale /dev/ttyBCM
	 * file that is still open may poll its wait queue (bcm_spi_poll()
	 * registers before it checks the session). A one-time leak on a
	 * terminal removal; the hub needs a reboot anyway. bcm_wake_lock is
	 * never taken (nothing to release).
	 */
	free_irq(spi->irq, priv);
	crownlte_shub_gate_close_done();
}

void bcm4773_debug_info(void)
{
	int pin_ttyBCM, pin_MCU_REQ, pin_MCU_RESP;
	int irq_enabled;

	if (g_bcm_gps) {
		pin_ttyBCM = gpiod_get_value(g_bcm_gps->host_req);
		pin_MCU_REQ = gpiod_get_value(g_bcm_gps->mcu_req);
		pin_MCU_RESP = gpiod_get_value(g_bcm_gps->mcu_resp);

		irq_enabled = atomic_read(&g_bcm_gps->irq_enabled);

		pr_info("[SSPBBD]: %s pin_ttyBCM:%d, pin_MCU_REQ:%d, pin_MCU_RESP:%d\n",
				__func__, pin_ttyBCM, pin_MCU_REQ, pin_MCU_RESP);
		pr_info("[SSPBBD]: %s irq_enabled:%d, frames_refused:%u\n",
				__func__, irq_enabled, g_bcm_gps->frames_refused);
	} else {
		//printk("[SSPBBD]:[%s] WARN!! bcm_gps didn't yet init, or removed\n", buf);
	}
}


static const struct spi_device_id bcm_spi_id[] = {
	{"ssp-spi", 0},
	{"BCM4773", 0},
	{}
};
MODULE_DEVICE_TABLE(spi, bcm_spi_id);

#ifdef CONFIG_OF
static struct of_device_id const match_table[] = {
	{ .compatible = "ssp,BCM4773",},
	{},
};
#endif

static const struct dev_pm_ops bcm_spi_pm_ops = {
	SET_SYSTEM_SLEEP_PM_OPS(bcm_spi_suspend, bcm_spi_resume)
};


static struct spi_driver bcm_spi_driver = {
	.id_table = bcm_spi_id,
	.probe = bcm_spi_probe,
	.remove = bcm_spi_remove,
	.shutdown = bcm_spi_shutdown,
	.driver = {
		.name = "brcm gps spi",
		.pm = &bcm_spi_pm_ops,
		.suppress_bind_attrs = true,
#ifdef CONFIG_OF
		.of_match_table = match_table
#endif
	},
};


//--------------------------------------------------------------
//
//			   Module init/exit
//
//--------------------------------------------------------------
static int __init bcm_spi_init(void)
{
	return spi_register_driver(&bcm_spi_driver);
}

static void __exit bcm_spi_exit(void)
{
	spi_unregister_driver(&bcm_spi_driver);
}

module_init(bcm_spi_init);
module_exit(bcm_spi_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("BCM SPI/SSI Driver");
