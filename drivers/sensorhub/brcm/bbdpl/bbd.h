/*
 * Copyright 2015 Broadcom Corporation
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

#ifndef __BBD_H__
#define __BBD_H__

struct device;
struct spi_device;

#pragma pack(4)

union long_union_t
{
	unsigned char uc[sizeof(unsigned long)];
	unsigned long ul;
};

union short_union_t
{
	unsigned char  uc[sizeof(unsigned short)];
	unsigned short us;
};
#pragma pack()


/* 4.9 used the fixed major 239; 6.12 allocates one (userspace uses names) */
enum {
	BBD_MINOR_SHMD	    = 0,
	BBD_MINOR_SENSOR    = 1,
	BBD_MINOR_CONTROL   = 2,
	BBD_MINOR_PATCH     = 3,
	//BBD_MINOR_SSI_SPI_DEBUG = 5,	//NOT supported yet
	BBD_DEVICE_INDEX
};

#define BBD_MAX_DATA_SIZE	 4096  /* max data size for transition  */

#define BBD_CTRL_RESET_REQ	"BBD:RESET_REQ"
#define ESW_CTRL_READY		"ESW:READY"
#define ESW_CTRL_NOTREADY	"ESW:NOTREADY"
#define ESW_CTRL_CRASHED	"ESW:CRASHED"
#define BBD_CTRL_DEBUG_ON       "BBD:DEBUG=1"
#define BBD_CTRL_DEBUG_OFF      "BBD:DEBUG=0"
#define BBD_CTRL_PASSTHRU_ON    "BBD:PassThru=1"
#define BBD_CTRL_PASSTHRU_OFF   "BBD:PassThru=0"
#define SSP_DEBUG_ON		"SSP:DEBUG=1"
#define SSP_DEBUG_OFF		"SSP:DEBUG=0"
#define SSI_DEBUG_ON		"SSI:DEBUG=1"
#define SSI_DEBUG_OFF		"SSI:DEBUG=0"
#define PZC_DEBUG_ON		"PZC:DEBUG=1"
#define PZC_DEBUG_OFF		"PZC:DEBUG=0"
#define RNG_DEBUG_ON		"RNG:DEBUG=1"
#define RNG_DEBUG_OFF		"RNG:DEBUG=0"
#define BBD_CTRL_SSI_PATCH_BEGIN	"SSI:PassThru=1"
#define BBD_CTRL_SSI_PATCH_END		"SSI:PassThru=0"
#define GPSD_SENSOR_ON		"GPSD:SENSOR_ON"
#define GPSD_SENSOR_OFF		"GPSD:SENSOR_OFF"
#define BBD_CTRL_GPS_ON		"GPSD:CORE_ON"
#define BBD_CTRL_GPS_OFF		"GPSD:CORE_OFF"
#define BBD_CTRL_LHD_STOP		"LHD:STOP"
//#define DEBUG_1HZ_STAT

#define HSI_ERROR_STATUS              0x2C
#define HSI_ERROR_STATUS_LPBK_ERROR       0x01
#define HSI_ERROR_STATUS_STRM_FIFO_OVFL   0x02
#define HSI_ERROR_STATUS_AHB_BUS_ERROR    0x04
#define HSI_ERROR_STATUS_PATCH_ERROR      0x10
#define HSI_ERROR_STATUS_ALL_ERRORS       (HSI_ERROR_STATUS_LPBK_ERROR|HSI_ERROR_STATUS_STRM_FIFO_OVFL|HSI_ERROR_STATUS_AHB_BUS_ERROR|HSI_ERROR_STATUS_PATCH_ERROR)

#define HSI_RNGDMA_RX_BASE_ADDR       0x40104040
#define HSI_RNGDMA_RX_SW_ADDR_OFFSET  0x40104050
#define HSI_RNGDMA_TX_BASE_ADDR       0x40104060
#define HSI_RNGDMA_TX_SW_ADDR_OFFSET  0x40104070
#define HSI_CTRL                      0x40104090
#define HSI_ADL_ABR_CONTROL           0x401040a0

#ifdef DEBUG_1HZ_STAT

enum {
	STAT_TX_LHD = 0,
	STAT_TX_SSP,
	STAT_TX_RPC,
	STAT_TX_TL,
	STAT_TX_SSI,

	STAT_RX_SSI,
	STAT_RX_TL,
	STAT_RX_RPC,
	STAT_RX_SSP,
	STAT_RX_LHD,

	STAT_MAX
};


struct bbd_stat {
	bool enabled;

	u64 ts_irq;

	u64 min_rx_lat; // = (u64)-1
	u64 min_rx_dur; // = (u64)-1

	u64 max_rx_lat; // = 0
	u64 max_rx_dur; // = 0

	volatile u64 stat[STAT_MAX];

	struct timer_list timer;
	struct work_struct work;
	struct workqueue_struct *workq;
};

extern struct bbd_stat stat1hz;

void bbd_update_stat(int index, unsigned int count);
void bbd_enable_stat(void);
void bbd_disable_stat(void);
#endif


/** callback for incoming data from 477x to senser hub driver **/
typedef struct {
	int (*on_packet)(void *ssh_data, const char *buf, size_t size);
	int (*on_packet_alarm)(void *ssh_data);
	int (*on_control)(void *ssh_data, const char *str_ctrl);
	int (*on_mcu_ready)(void *ssh_data, bool ready);
	int (*on_mcu_reset)(void *ssh_data, bool IsNoResp);
} bbd_callbacks;

extern void	bbd_register(void *ext_data, bbd_callbacks *pcallbacks);
extern ssize_t	bbd_send_packet(unsigned char *buf, size_t size);
extern ssize_t	bbd_pull_packet(unsigned char *buf, size_t size, unsigned int timeout_ms);
extern int	bbd_mcu_reset(bool IsNoResp);
extern int	bbd_init(struct device *dev);

/*
 * crownlte S2: the SSP side, called directly instead of through the 4.9
 * fake "dummy" spi_device (ssp_dev.c).
 */
void *ssp_bbd_probe(struct spi_device *spi);
void ssp_bbd_suspend(void *ssp_data);
void ssp_bbd_resume(void *ssp_data);

/* shared between bbd.c, bbd_rpc_lh.c, bcm_gps_spi.c and ssp_bbd.c */
ssize_t bbd_sensor_write(const char *buf, size_t size);
s64 get_sensor_time_delta_us(void);
ssize_t bbd_request_mcu(bool on);
void bcm_on_packet_received(void *_priv, unsigned char *data, unsigned int size);
void bbd_parse_asic_data(unsigned char *pucData, unsigned short usLen,
		void (*to_gpsd)(unsigned char *packet, unsigned short len, void *priv), void *priv);
/*
 * crownlte S2 (Sol R7 audit, R8 S3): RX decoder resets, with the RX worker
 * drained or under xfer_lock: framing only at every ttyBCM open; framing and
 * link (sequence/ack, reliable channel) when the hub restarts or the
 * session changes
 */
void bbd_parse_asic_reset_framing(void);
void bbd_parse_asic_reset_link(void);
/* the hub was powered on or a patch download starts (takes xfer_lock) */
void bcm_spi_hub_restarted(const char *why, void (*also_reset)(void *), void *arg);
/* X2: fn under xfer_lock (serialised with the RX worker); xfer_lock not held */
void bcm_spi_rx_serialized(void (*fn)(void *), void *arg);
void bbd_hub_restarted(const char *why);
void ssp_bbd_link_restarted(void *ssp_data);
/* R16 (Sol R15-S1): terminal teardown on removal / failed init */
void bbd_teardown(const char *why);
void ssp_bbd_teardown(void *ssp_data);

/*
 * crownlte S2 (Sol R1 #3b): TX policy for /dev/ttyBCM (bbd_rpc_lh.c) and
 * the state it consults (bbd.c): the patch download window and the SSP
 * packets the kernel itself queued for lhd to relay.
 */
struct bbd_tl_filter;
struct bbd_tl_filter *bbd_tl_filter_alloc(void);
void bbd_tl_filter_free(struct bbd_tl_filter *f);
void bbd_tl_filter_reset(struct bbd_tl_filter *f);
size_t bbd_tl_filter_pending(struct bbd_tl_filter *f);
size_t bbd_tl_filter_max_pending(void);
int bbd_tl_filter_tx(struct bbd_tl_filter *f, const unsigned char *in, size_t n,
		     unsigned char *out, size_t outcap, size_t *outlen);
struct circ_buf;
size_t bbd_tl_filter_room(struct bbd_tl_filter *f, size_t ring_space);
int bbd_tl_filter_tx_ring(struct bbd_tl_filter *f, const unsigned char *in, size_t n,
			  struct circ_buf *circ, size_t ringsize,
			  unsigned char *scratch, size_t scratchcap, size_t *queued);
int bbd_dlw_account(const unsigned char *payload, size_t n, const char **why);
int bbd_blob_follow(const unsigned char *blob, size_t blob_len, size_t *cursor,
		    int *hdr, const unsigned char *p, size_t n);
/* R14: as bbd_blob_follow(), plus a learned per-frame blob-side skip */
int bbd_blob_follow_rec(const unsigned char *blob, size_t blob_len, size_t *cursor,
			int *hdr, int *skip, const unsigned char *p, size_t n);
void bbd_dlw_close(const char *why);
bool bbd_sensor_req_match(const unsigned char *payload, size_t n);
/*
 * R13 F2: lhd->chip content rules (rpc ids, relay match, internal-packet
 * window/budget): false (default) = audit (forward, count, log new ids
 * once), true = enforce (DT samsung,shub-tx-enforce). Framing integrity and
 * buffer/ring bounds are always enforced.
 */
extern bool bbd_tl_filter_enforce;
/* every RPC lhd sends (R13 F2): per-id patch-window measure */
void bbd_dlw_note_rpc(unsigned int id, const unsigned char *p, size_t n);

/*
 * Sol R4/R5: a hub session was retired (its lhd execution ended while one of
 * its descriptors lives on elsewhere) or ended (its last file closed).
 * Quiesce and reset the transport, SSP and the BBD state so the next session
 * starts clean. Called with the session mutex held, never from the
 * transport's own paths.
 */
void bcm_spi_session_retired(void);
void bbd_session_retired(void);
/* Sol R5 #3: stop SSP producers and invalidate queued MCU-ready work */
void ssp_bbd_session_retired(void *ssp_data);

/* crownlte S2 hard guard G2: the only RAM patch 6.12 serves */
#define BBD_PATCH_SHA256	"5568dff066916b1092f4e5971bf400731eea0800abc08177d15410a808020537"
#define BBD_PATCH_SIZE		851283
/*
 * kernel-initiated hub resets (LHD killer or RESET_REQ), R13 F4: at most 3
 * per 5 min, then a backoff of 1 min doubling up to 5 min; never per boot
 */
#define BBD_RESET_BURST		3
#define BBD_RESET_WINDOW_MS	300000
#define BBD_RESET_BACKOFF_MS	60000
#define BBD_RESET_BACKOFF_MAX_MS	300000
#endif /* __BBD_H__ */
