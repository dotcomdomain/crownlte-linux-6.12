// SPDX-License-Identifier: GPL-2.0
/*
 * crownlte audio stage A5: the ABOX ASoC side (Documentation/crownlte/
 * audio-a5.md).
 *
 * A port of the parts of the Samsung 4.9 ABOX driver that the Lineage
 * audio HAL uses, on top of the A2 ABOX service (the firmware boot path of
 * drivers/soc/samsung/exynos9810-abox-a2.c, kept running after its
 * self-test, include/soc/samsung/exynos9810-abox-a2.h):
 *   4.9 sound/soc/samsung/abox/abox.c       DAIs RDMA0-7 WDMA0-4 SIFS0-2,
 *       controls, DAPM widgets/routes, sif rate/format bookkeeping, IPC
 *       helpers, component controls reported by the firmware,
 *       abox_hw_params_fixup_helper(), abox_register_bclk_usage()
 *   4.9 sound/soc/samsung/abox/abox_rdma.c, abox_wdma.c  PCM ops (all
 *       through IPC to the firmware, which runs the DMA engines)
 *   4.9 sound/soc/samsung/abox/abox_if.c    UAIF0-3 / DSIF DAIs + controls
 * One component instead of the 4.9 abox + abox_rdma/wdma + abox_if
 * components, all with the 4.9 "ABOX" name prefix (from the card), so the
 * control and widget names are the 4.9 ones.
 *
 * Not ported (A5 says what remains): compressed offload (RDMA5 is a
 * compress device that refuses to open, as the 4.9 numbering needs a
 * compress device there), ION/mmap-fd buffers and their hwdep, the call
 * DMAs RDMA4/WDMA2 (VSS/modem), VTS and DP (placeholder DAIs that refuse
 * to open), the effect component, PM QoS / CPU gears (the AUD domain stays
 * at its boot DVFS level), the "try to asrc off" quirk, 44.1 kHz-family
 * UAIF rates (they need a PLL_AUD rate change), dump/log/debug files.
 *
 * Speaker gate (no MAX98512 driver exists in A5): UAIF1 (the amp link)
 * cannot start, "UAIF1 SPK" and "UAIF4 SPK" accept only RESERVED, the
 * firmware's "ERAP info DSM On"/"Bypass On" and the "VI Sensing" ERAP
 * accept only 0; each refusal is counted (speaker_routes_dropped).
 */

#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <sound/compress_driver.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include <sound/tlv.h>
#include <soc/samsung/exynos9810-abox-a2.h>
#include <soc/samsung/crownlte_loglimit.h>

#include "crownlte-a5.h"

#define A5 "audio A5: "

/* ---- 4.9 include/sound/samsung/abox_ipc.h (the firmware ABI) ---------- */

#define IPC_SYSTEM		1
#define IPC_PCMPLAYBACK		2
#define IPC_PCMCAPTURE		3
#define IPC_ERAP		5
#define IPC_ABOX_CONFIG		0xa

enum {
	PCM_PLTDAI_OPEN = 11, PCM_PLTDAI_CLOSE = 12, PCM_PLTDAI_HW_PARAMS = 14,
	PCM_PLTDAI_HW_FREE = 15, PCM_PLTDAI_PREPARE = 16, PCM_PLTDAI_TRIGGER = 17,
	PCM_PLTDAI_POINTER = 18, PCM_SET_BUFFER = 20, PCM_PLTDAI_ACK = 22,
};

enum { REALTIME_OPEN = 1, REALTIME_CLOSE = 2, REALTIME_STOP = 7 };
enum { ERAP_ECHO_CANCEL, ERAP_VI_SENSE, ERAP_TYPE_COUNT };

enum abox_configmsg {
	SET_MIXER_SAMPLE_RATE = 1, SET_OUT1_SAMPLE_RATE, SET_OUT2_SAMPLE_RATE,
	SET_RECP_SAMPLE_RATE, SET_INMUX0_SAMPLE_RATE, SET_INMUX1_SAMPLE_RATE,
	SET_INMUX2_SAMPLE_RATE, SET_INMUX3_SAMPLE_RATE, SET_INMUX4_SAMPLE_RATE,
	SET_MIXER_FORMAT = 0x10, SET_OUT1_FORMAT, SET_OUT2_FORMAT, SET_RECP_FORMAT,
	SET_INMUX0_FORMAT, SET_INMUX1_FORMAT, SET_INMUX2_FORMAT, SET_INMUX3_FORMAT,
	SET_INMUX4_FORMAT,
};
#define A5_NUM_SIF	9

#define ABOX_SET_MODE				0x50
#define ABOX_SET_TYPE				0x60
#define ABOX_REPORT_COMPONENT			0xc0
#define ABOX_UPDATE_COMPONENT_CONTROL		0xc1
#define ABOX_REQUEST_COMPONENT_CONTROL		0xc2
#define ABOX_REPORT_COMPONENT_CONTROL		0xc3

/*
 * ABOX_IPC_MSG: ipcid, task_id, then the union. Its first word is always the
 * message type; p[] is the rest. pcmtask: p[0] channel_id, p[1..] param;
 * system: p[0..2] param1..3, p[3..] bundle; config: p[0..1] param1..2;
 * erap onoff: p[0] type, p[1] channel_no, p[2] version.
 */
struct a5_msg {
	u32 ipcid;
	s32 task_id;
	u32 msgtype;
	s32 p[(ABOX_SVC_MSG_SIZE - 12) / 4];
};
static_assert(sizeof(struct a5_msg) == ABOX_SVC_MSG_SIZE);
#define A5_BUNDLE_WORDS	185	/* 4.9 param_bundle[740] */

/* 4.9 ABOX_COMPONENT_DESCRIPTIOR / ABOX_COMPONENT_CONTROL */
struct a5_fw_control {
	u32 id;
	char name[16];
	u32 count;
	s32 min, max;
};
static_assert(sizeof(struct a5_fw_control) == 32);

struct a5_fw_desc_head {
	u32 id;
	char name[16];
	u32 control_count;
};
static_assert(sizeof(struct a5_fw_desc_head) == 24);

/* ---- 4.9 sound/soc/samsung/abox/abox.h (SFR) -------------------------- */

#define ABOX_IP_INDEX			0x0000
#define ABOX_VERSION			0x0004
#define ABOX_SYSPOWER_CTRL		0x0010
#define ABOX_SYSPOWER_STATUS		0x0014
#define ABOX_SYSTEM_CONFIG0		0x0020
#define ABOX_REMAP_MASK			0x0024
#define ABOX_REMAP_ADDR			0x0028
#define ABOX_DYN_CLOCK_OFF		0x0030
#define ABOX_QCHANNEL_DISABLE		0x0038
#define ABOX_ROUTE_CTRL0		0x0040
#define ABOX_ROUTE_CTRL1		0x0044
#define ABOX_ROUTE_CTRL2		0x0048
#define ABOX_SPUS_CTRL0			0x0200
#define ABOX_SPUS_CTRL1			0x0204
#define ABOX_SPUS_CTRL2			0x0208
#define ABOX_SPUS_CTRL3			0x020c
#define ABOX_SPUS_CTRL_SIFS_CNT0	0x0280
#define ABOX_SPUS_CTRL_SIFS_CNT1	0x0284
#define ABOX_SPUM_CTRL0			0x0300
#define ABOX_SPUM_CTRL1			0x0304
#define ABOX_SPUM_CTRL2			0x0308
#define ABOX_SPUM_CTRL3			0x030c
#define ABOX_UAIF_CTRL0(x)		(0x0500 + (x) * 0x10)
#define ABOX_UAIF_CTRL1(x)		(0x0504 + (x) * 0x10)
#define ABOX_UAIF_STATUS(x)		(0x050c + (x) * 0x10)
#define ABOX_DSIF_CTRL			0x0550
#define ABOX_DSIF_STATUS		0x0554
#define ABOX_RDMA_VOL_FACTOR3		0x1318
#define ABOX_RDMA_CTRL0(x)		(0x1000 + (x) * 0x100)
#define ABOX_WDMA_CTRL(x)		(0x2000 + (x) * 0x100)
#define  ABOX_DMA_ENABLE		BIT(0)
#define ABOX_MAX_REGISTER		0x2d0c

/* SPUS_CTRL0 nibble x: bit 0 ASRC, bits 2:1 OUT select, bit 3 IN select */
#define SRC_ASRC_L(x)			(4 * (x))
#define SRC_OUT_L(x)			(4 * (x) + 1)
#define SRC_IN_L(x)			(4 * (x) + 3)
/* SPUS_CTRL1 */
#define SIFS_OUT1_SEL_L			16
#define SIFS_OUT2_SEL_L			19
#define SIFM_IN_SEL_L			22
#define SPUS_MIXP_FORMAT		GENMASK(4, 0)
/* SPUS_CTRL2/3 */
#define SPUS_MIXP_FLUSH			BIT(0)
#define SPUS_SIFS1_FLUSH		BIT(0)
#define SPUS_SIFS2_FLUSH		BIT(1)
#define SPUS_SIFM_FLUSH			BIT(2)
#define SIFS0_CNT_VAL			GENMASK(15, 0)
#define SIFS1_CNT_VAL			GENMASK(31, 16)
#define SIFS2_CNT_VAL			GENMASK(15, 0)
/* SPUM_CTRL0: RSRC bit 0 ASRC; NSRC x nibble x+1: bit 0 ASRC, bit 3 OUT */
#define RSRC_ASRC_L			0
#define NSRC_ASRC_L(x)			(4 * (x) + 4)
#define NSRC_OUT_L(x)			(4 * (x) + 7)
/* SPUM_CTRL1 */
#define SIFMS_OUT_SEL_L			16
#define RECP_SRC_FORMAT			GENMASK(12, 8)
#define RECP_SRC_VALID_L		0
#define RECP_SRC_VALID_H		1
/* SPUM_CTRL2/3 */
#define SPUM_RECP_FLUSH			BIT(0)
#define SPUM_SIFM_FLUSH(x)		BIT(x)
/* ROUTE_CTRL0: UAIF x SPK nibble x, SPUSM (CTRL1) 19:16, DSIF 23:20 */
#define ROUTE_UAIF_SPK_L(x)		(4 * (x))
#define ROUTE_UAIF_SPK(x)		GENMASK(4 * (x) + 3, 4 * (x))
#define ROUTE_SPUSM_L			16
#define ROUTE_DSIF_L			20
#define ROUTE_NSRC_L(x)			(4 * (x))
#define ROUTE_NSRC(x)			GENMASK(4 * (x) + 3, 4 * (x))
#define ROUTE_RSRC_L(x)			(4 * (x))
/* UAIF CTRL0 */
#define UAIF_DATA_MODE			BIT(4)
#define UAIF_IRQ_MODE			BIT(3)
#define UAIF_MODE			BIT(2)	/* 1 = ABOX is clock master */
#define UAIF_MIC_ENABLE			BIT(1)
#define UAIF_SPK_ENABLE			BIT(0)
/* UAIF CTRL1 */
#define UAIF_FORMAT			GENMASK(28, 24)
#define UAIF_BCLK_POLARITY		BIT(23)
#define UAIF_WS_MODE			BIT(22)
#define UAIF_WS_POLAR			BIT(21)
#define UAIF_SLOT_MAX			GENMASK(20, 18)
#define UAIF_SBIT_MAX			GENMASK(17, 12)
#define UAIF_VALID_STR			GENMASK(11, 6)
#define UAIF_VALID_END			GENMASK(5, 0)
/* QCHANNEL_DISABLE bit = 4.9 enum qchannel: ABOX_BCLK_UAIF0 = 2 */
#define QCH_BCLK_UAIF(x)		BIT(2 + (x))

/* 4.9 abox.h buffer limits and fixed IOVAs */
#define BUFFER_BYTES_MAX		SZ_128K
#define PERIOD_BYTES_MIN		SZ_128
#define PERIOD_BYTES_MAX		(BUFFER_BYTES_MAX / 2)
#define IOVA_RDMA_BUFFER(x)		(0x91000000UL + SZ_1M * (x))
#define IOVA_WDMA_BUFFER(x)		(0x92000000UL + SZ_1M * (x))
#define ABOX_DMA_TIMEOUT_US		40000	/* 4.9 ABOX_DMA_TIMEOUT_NS */

#define ABOX_SAMPLE_FORMATS (SNDRV_PCM_FMTBIT_S16 | SNDRV_PCM_FMTBIT_S24 | \
			     SNDRV_PCM_FMTBIT_S32)

/* PLL_AUD: 4.9 AUD_PLL_RATE_HZ_FOR_48000 (what SBoot left, A2 log) */
#define AUD_PLL_RATE_HZ_FOR_48000	1179648040UL
#define AUD_PLL_TOLERANCE_HZ		100000UL
#define UAIF_MAX_DIV			512	/* 4.9 DT uaif_max_div */

#define A5_MAX_FW_COMPONENTS		16	/* 4.9 abox_data.components[16] */
#define A5_MAX_FW_CONTROLS		32
#define A5_NUM_FW_PRE			4	/* a5_fw_pre[] */
#define A5_FW_CONTROL_WAIT_MS		1000

enum a5_dma_type { DMA_NORMAL, DMA_SYNC, DMA_CALL, DMA_COMPRESS, DMA_REALTIME, DMA_VI };

/* 4.9 DT abox_rdma@ / abox_wdma@ "type" */
static const u8 a5_rdma_type[A5_NUM_RDMA] = {
	DMA_NORMAL, DMA_NORMAL, DMA_NORMAL, DMA_SYNC, DMA_CALL, DMA_COMPRESS,
	DMA_REALTIME, DMA_REALTIME,
};
static const u8 a5_wdma_type[A5_NUM_WDMA] = {
	DMA_REALTIME, DMA_NORMAL, DMA_CALL, DMA_REALTIME, DMA_VI,
};

struct a5;

struct a5_dma {
	struct a5 *a;
	int id;				/* 0..7 RDMA, 0..4 WDMA */
	bool capture;
	u8 type;
	unsigned long iova;
	struct snd_dma_buffer buf;	/* coherent (NC), mapped at iova for good */
	bool mapped;
	struct mutex sub_mutex;		/* substream lifetime vs the period work */
	struct snd_pcm_substream *substream;
	u32 pointer;			/* last firmware position (IOVA) */
	bool running;
	bool ack_enabled;
	struct work_struct period_work;
	atomic_t periods, bad_pointer;
};

struct a5_uaif {
	struct clk *bclk, *bclk_gate;
	struct pinctrl_state *pins, *idle;
	unsigned int width, channels, rate;	/* "UAIFn width/channel/rate" */
	unsigned long audif_rate;	/* 4.9 audif_rates[] */
	int users;
	bool clk_on;
};

struct a5_fw_ctl {
	struct a5 *a;
	u32 desc_id, ctl_id;
	char desc_name[17], ctl_name[17];
	unsigned int count;
	int min, max;
	int *cache;
	bool gated;		/* the DSM controls: only 0 is accepted */
	const char *kname;	/* "<component> <control>", allocated once */
	bool added;		/* the kcontrol exists on the card (Sol R2 A5 S4) */
	/*
	 * A5b R1: a placeholder registered at card registration from the
	 * static firmware table (a5_fw_pre[]). Until the firmware reported
	 * the same component and the service is up, get/put use .cache only
	 * (.dirty = written since the firmware last got it); then it is
	 * "live" and works as a reported control. Under ctl_mutex.
	 */
	bool pre, live, dirty;
	/*
	 * int10 r1: a value was written since boot (put). At a system suspend
	 * every written control is marked dirty: the firmware boots again at
	 * resume with its defaults, and start_work replays them (4.9
	 * abox_cache_components() / abox_restore_components(); 4.9 replays
	 * every control, also never-written ones as 0, this only the written).
	 */
	bool written;
};

struct a5_fw_comp {
	u32 addr;		/* firmware address of the descriptor */
	bool read;		/* descriptor published */
	bool dup;		/* same component name as an earlier report: ignored */
	bool complete;		/* every control of it added to the card */
	bool pre_checked;	/* A5b R1: compared with the placeholders */
	bool pre_bound;		/* A5b R1: absorbed by its placeholder, not added */
	bool bound;		/* A5b R1 placeholder: the firmware reported it */
	bool abandoned;		/* A5b R1 placeholder: removed, the report is added */
	u32 id;
	char name[17];
	unsigned int nctl;
	struct a5_fw_ctl *ctl;
};

struct a5 {
	struct device *dev;
	struct device *abox;		/* the A2 ABOX boot device */
	struct regmap *regmap;
	struct snd_soc_component *cmpnt;	/* under comp_mutex */
	struct abox_svc_client client;
	bool dead;			/* the A2 service failed for good */
	/*
	 * A5b: false until the service runs and start_work synced the
	 * register cache and replayed the config IPCs (under lock); until
	 * then the regmap is cache-only, config IPCs are only recorded and
	 * PCM/UAIF opens are refused.
	 */
	bool svc_up;
	int sync_err;			/* last start_work failure, 0 = none */
	bool replaying;			/* start_work sends the config IPCs (lock) */
	unsigned int start_tries;	/* start_work attempts (lock) */
	bool vol_factor3_set;
	struct delayed_work start_work;
	struct work_struct dead_work;
	struct clk *clk_audif, *clk_bus, *clk_pll;
	struct pinctrl *pinctrl;
	struct mutex lock;		/* sif state, uaif state, audif */
	/* integration-10: CMU_AUD / AUD pinctrl sections bounded (no-deadline A2 gate) */
	struct mutex bound_mutex;
	struct exynos9810_a2_bound bound;

	struct a5_dma rdma[A5_NUM_RDMA], wdma[A5_NUM_WDMA];
	struct a5_uaif uaif[A5_NUM_UAIF];

	/* 4.9 abox_data sif_* (index = abox_sif_idx()) */
	unsigned int sif_rate[A5_NUM_SIF], sif_rate_min[A5_NUM_SIF];
	snd_pcm_format_t sif_format[A5_NUM_SIF], sif_format_min[A5_NUM_SIF];
	unsigned int sif_channels[A5_NUM_SIF], sif_channels_min[A5_NUM_SIF];
	bool sif_auto_config[A5_NUM_SIF];
	unsigned int erap_status[ERAP_TYPE_COUNT];
	unsigned int audio_mode, sound_type;
	long vol_factor3;

	/*
	 * firmware component controls (4.9 abox_register_component()).
	 * comp_mutex guards comp[] beyond .addr, nctl_registered and cmpnt; it
	 * is never held while controls are added (card controls_rwsem, Sol R1
	 * A5 S4). comp_lock guards comp[].addr and ncomp against the IRQ.
	 */
	struct mutex comp_mutex;
	spinlock_t comp_lock;
	struct a5_fw_comp comp[A5_MAX_FW_COMPONENTS];
	struct a5_fw_comp pre[A5_NUM_FW_PRE];	/* A5b R1 placeholders */
	unsigned int ncomp, nctl_registered;
	unsigned int fw_replay_err;	/* A5b R1: placeholder replays that failed */
	struct work_struct comp_work;
	struct mutex ctl_mutex;		/* one REQUEST_COMPONENT_CONTROL at a time */
	wait_queue_head_t ctl_wait;
	/*
	 * int10 r2 (Sol R2-S1): PCM opens and UAIF startups wait here
	 * (interruptibly, bounded) until the ABOX is usable for streams:
	 * svc_up (service RUNNING, register cache synced, config and firmware
	 * values replayed), or fail at once when it cannot become usable
	 * (service failed, card quarantine). Woken on every change of those.
	 */
	wait_queue_head_t ready_wq;
	bool quarantined;		/* the card cut audio for the boot */
	struct a5_msg ctl_report;	/* last ABOX_REPORT_COMPONENT_CONTROL */
	u32 ctl_report_seq;		/* under comp_lock */
};

static atomic_t a5_speaker_drops = ATOMIC_INIT(0);
static struct a5 *a5_global;		/* the one ABOX ASoC instance (for the fixup) */

void crownlte_a5_speaker_route_dropped(struct device *dev, const char *what)
{
	int n = atomic_inc_return(&a5_speaker_drops);

	dev_warn_ratelimited(dev, A5 "speaker gate: %s refused (amps stay unbound until A6; speaker_routes_dropped=%d)\n",
			     what, n);
}
EXPORT_SYMBOL_GPL(crownlte_a5_speaker_route_dropped);

unsigned int crownlte_a5_speaker_routes_dropped(void)
{
	return atomic_read(&a5_speaker_drops);
}
EXPORT_SYMBOL_GPL(crownlte_a5_speaker_routes_dropped);

/* ---- service access ---------------------------------------------------- */

static int a5_ipc(struct a5 *a, struct a5_msg *m)
{
	int ret = exynos9810_abox_svc_ipc(a->abox, m, sizeof(*m));

	if (ret)
		dev_err_ratelimited(a->dev, A5 "IPC %u msgtype %u failed: %d\n", m->ipcid,
				    m->msgtype, ret);
	return ret;
}

static int a5_reg_read(void *ctx, unsigned int reg, unsigned int *val)
{
	struct a5 *a = ctx;
	u32 v;
	int ret = exynos9810_abox_svc_sfr_read(a->abox, reg, &v);

	if (!ret)
		*val = v;
	return ret;
}

static int a5_reg_write(void *ctx, unsigned int reg, unsigned int val)
{
	struct a5 *a = ctx;

	return exynos9810_abox_svc_sfr_update(a->abox, reg, ~0U, val);
}

static int a5_reg_update_bits(void *ctx, unsigned int reg, unsigned int mask,
			      unsigned int val)
{
	struct a5 *a = ctx;

	return exynos9810_abox_svc_sfr_update(a->abox, reg, mask, val);
}

/*
 * A5b: the 4.9 ABOX regmap cache (abox.c abox_regmap_config: rbtree cache,
 * abox_reg_defaults_9810, the volatile and readable lists), so the card
 * can register before the service runs: until then every access is
 * cache-only, and start_work syncs what differs from the defaults (4.9
 * abox_restore_register() after each firmware boot). Writeable: only the
 * registers this driver writes (4.9 also listed SYSPOWER_CTRL, the remap,
 * SYSTEM_CONFIG0, DYN_CLOCK_OFF and VOL_FACTOR: never written from here).
 */
static const struct reg_default a5_reg_defaults[] = {
	{ 0x0000, 0x41424F58 }, { 0x0010, 0x00000000 }, { 0x0014, 0x00000000 },
	{ 0x0020, 0x00004444 }, { 0x0024, 0xFFF00000 }, { 0x0028, 0x17D00000 },
	{ 0x0030, 0x7FFFFFFF }, { 0x0038, 0x00000000 }, { 0x0040, 0x00000000 },
	{ 0x0044, 0x00000000 }, { 0x0048, 0x00000000 }, { 0x0200, 0x00000000 },
	{ 0x0204, 0x00000000 }, { 0x0208, 0x00000000 }, { 0x020C, 0x00000000 },
	{ 0x0220, 0x00000000 }, { 0x0224, 0x00000000 }, { 0x0228, 0x00000000 },
	{ 0x022C, 0x00000000 }, { 0x0230, 0x00000000 }, { 0x0234, 0x00000000 },
	{ 0x0238, 0x00000000 }, { 0x023C, 0x00000000 }, { 0x0240, 0x00000000 },
	{ 0x0260, 0x00000000 }, { 0x0280, 0x00000000 }, { 0x0284, 0x00000000 },
	{ 0x0300, 0x00000000 }, { 0x0304, 0x00000000 }, { 0x0308, 0x00000000 },
	{ 0x030C, 0x00000000 }, { 0x0320, 0x00000000 }, { 0x0324, 0x00000000 },
	{ 0x0328, 0x00000000 }, { 0x032C, 0x00000000 }, { 0x0330, 0x00000000 },
	{ 0x0334, 0x00000000 }, { 0x0338, 0x00000000 }, { 0x033C, 0x00000000 },
	{ 0x0340, 0x00000000 }, { 0x0344, 0x00000000 }, { 0x0348, 0x00000000 },
	{ 0x0500, 0x01000010 }, { 0x0504, 0x00000000 }, { 0x050C, 0x00000000 },
	{ 0x0510, 0x01000010 }, { 0x0514, 0x00000000 }, { 0x051C, 0x00000000 },
	{ 0x0520, 0x01000010 }, { 0x0524, 0x00000000 }, { 0x052C, 0x00000000 },
	{ 0x0530, 0x01000010 }, { 0x0534, 0x00000000 }, { 0x053C, 0x00000000 },
	{ 0x0540, 0x01000010 }, { 0x0544, 0x00000000 }, { 0x054C, 0x00000000 },
	{ 0x0550, 0x00000000 }, { 0x0554, 0x00000000 }, { 0x1318, 0x00000000 },
};

static bool a5_volatile_reg(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case ABOX_SYSPOWER_CTRL:
	case ABOX_SYSPOWER_STATUS:
	case ABOX_SPUS_CTRL2:
	case ABOX_SPUS_CTRL3:
	case ABOX_SPUM_CTRL2:
	case ABOX_SPUM_CTRL3:
	case ABOX_UAIF_STATUS(0):
	case ABOX_UAIF_STATUS(1):
	case ABOX_UAIF_STATUS(2):
	case ABOX_UAIF_STATUS(3):
	case ABOX_UAIF_STATUS(4):
	case ABOX_DSIF_STATUS:
		return true;
	default:
		return false;
	}
}

static bool a5_writeable_reg(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case ABOX_QCHANNEL_DISABLE:
	case ABOX_ROUTE_CTRL0:
	case ABOX_ROUTE_CTRL1:
	case ABOX_ROUTE_CTRL2:
	case ABOX_SPUS_CTRL0:
	case ABOX_SPUS_CTRL1:
	case ABOX_SPUS_CTRL2:
	case ABOX_SPUS_CTRL3:
	case ABOX_SPUS_CTRL_SIFS_CNT0:
	case ABOX_SPUS_CTRL_SIFS_CNT1:
	case ABOX_SPUM_CTRL0:
	case ABOX_SPUM_CTRL1:
	case ABOX_SPUM_CTRL2:
	case ABOX_SPUM_CTRL3:
	case ABOX_DSIF_CTRL:
		return true;
	default:
		return reg >= ABOX_UAIF_CTRL0(0) && reg <= ABOX_UAIF_CTRL1(4) &&
		       (reg - ABOX_UAIF_CTRL0(0)) % 0x10 <= 4;
	}
}

static bool a5_readable_reg(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case ABOX_IP_INDEX:
	case ABOX_VERSION:
	case ABOX_SYSPOWER_CTRL:
	case ABOX_SYSPOWER_STATUS:
	case ABOX_SYSTEM_CONFIG0:
	case ABOX_REMAP_MASK:
	case ABOX_REMAP_ADDR:
	case ABOX_DYN_CLOCK_OFF:
	case ABOX_DSIF_STATUS:
	case ABOX_RDMA_VOL_FACTOR3:
		return true;
	default:
		return a5_writeable_reg(dev, reg) || a5_volatile_reg(dev, reg);
	}
}

static const struct regmap_config a5_regmap_config = {
	.reg_bits = 32,
	.val_bits = 32,
	.reg_stride = 4,
	.max_register = ABOX_MAX_REGISTER,
	.reg_read = a5_reg_read,
	.reg_write = a5_reg_write,
	.reg_update_bits = a5_reg_update_bits,
	.volatile_reg = a5_volatile_reg,
	.readable_reg = a5_readable_reg,
	.writeable_reg = a5_writeable_reg,
	.reg_defaults = a5_reg_defaults,
	.num_reg_defaults = ARRAY_SIZE(a5_reg_defaults),
	.cache_type = REGCACHE_MAPLE,
};

/*
 * Config IPCs (SIF rate/format, ERAP, audio mode, sound type): sent while
 * the service is up; before that only the state is kept (the callers
 * store it) and start_work replays it (4.9 abox_restore_data()). a->lock
 * held.
 */
static int a5_cfg_ipc(struct a5 *a, struct a5_msg *m)
{
	if (!a->svc_up && !a->replaying)
		return 0;
	return a5_ipc(a, m);
}

static u32 a5_sfr(struct a5 *a, u32 reg)
{
	u32 v = 0;

	if (exynos9810_abox_svc_sfr_read(a->abox, reg, &v))
		return 0;
	return v;
}

/* ---- sif bookkeeping (4.9 abox.c, verbatim semantics) ------------------ */

static int a5_sif_idx(unsigned int configmsg)
{
	return configmsg - (configmsg < SET_MIXER_FORMAT ? SET_MIXER_SAMPLE_RATE :
			    SET_MIXER_FORMAT);
}

static unsigned int a5_get_sif_rate(struct a5 *a, unsigned int msg)
{
	int i = a5_sif_idx(msg);

	return a->sif_auto_config[i] && a->sif_rate_min[i] > a->sif_rate[i] ?
	       a->sif_rate_min[i] : a->sif_rate[i];
}

static snd_pcm_format_t a5_get_sif_format(struct a5 *a, unsigned int msg)
{
	int i = a5_sif_idx(msg);

	return a->sif_auto_config[i] &&
	       (__force int)a->sif_format_min[i] > (__force int)a->sif_format[i] ?
	       a->sif_format_min[i] : a->sif_format[i];
}

static unsigned int a5_get_sif_channels(struct a5 *a, unsigned int msg)
{
	int i = a5_sif_idx(msg);

	return a->sif_auto_config[i] && a->sif_channels_min[i] > a->sif_channels[i] ?
	       a->sif_channels_min[i] : a->sif_channels[i];
}

static snd_pcm_format_t a5_width_to_format(int width)
{
	switch (width) {
	case 24:
		return SNDRV_PCM_FORMAT_S24;
	case 32:
		return SNDRV_PCM_FORMAT_S32;
	default:
		return SNDRV_PCM_FORMAT_S16;
	}
}

/* 4.9 abox_get_format() */
static u32 a5_hw_format(int width, int channels)
{
	u32 ret = channels - 1;

	switch (width) {
	case 16:
		ret |= 1 << 3;
		break;
	case 24:
		ret |= 2 << 3;
		break;
	case 32:
		ret |= 3 << 3;
		break;
	}
	return ret;
}

/* 4.9 abox_sample_rate_put_ipc(); a->lock held */
static int a5_sif_rate_ipc(struct a5 *a, unsigned int val, unsigned int rate_msg)
{
	struct a5_msg m = { .ipcid = IPC_ABOX_CONFIG, .msgtype = rate_msg };

	a->sif_rate[a5_sif_idx(rate_msg)] = val;
	m.p[0] = a5_get_sif_rate(a, rate_msg);
	return a5_cfg_ipc(a, &m);
}

/* 4.9 abox_sif_format_put_ipc(); a->lock held */
static int a5_sif_format_ipc(struct a5 *a, snd_pcm_format_t format, int channels,
			     unsigned int fmt_msg)
{
	struct a5_msg m = { .ipcid = IPC_ABOX_CONFIG, .msgtype = fmt_msg };
	int i = a5_sif_idx(fmt_msg);
	int width;

	a->sif_format[i] = format;
	a->sif_channels[i] = channels;
	width = snd_pcm_format_width(a5_get_sif_format(a, fmt_msg));
	switch (fmt_msg) {
	case SET_MIXER_FORMAT:
		regmap_update_bits(a->regmap, ABOX_SPUS_CTRL1, SPUS_MIXP_FORMAT,
				   a5_hw_format(snd_pcm_format_width(format), channels));
		break;
	case SET_RECP_FORMAT:
		regmap_update_bits(a->regmap, ABOX_SPUM_CTRL1, RECP_SRC_FORMAT,
				   FIELD_PREP(RECP_SRC_FORMAT,
					      a5_hw_format(snd_pcm_format_width(format),
							   channels)));
		break;
	}
	m.p[0] = width;
	m.p[1] = a5_get_sif_channels(a, fmt_msg);
	return a5_cfg_ipc(a, &m);
}

/* ---- controls (4.9 abox_cmpnt_controls) -------------------------------- */

static int a5_sif_rate_get(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct a5 *a = snd_soc_component_get_drvdata(snd_soc_kcontrol_component(k));
	struct soc_mixer_control *mc = (void *)k->private_value;

	mutex_lock(&a->lock);
	u->value.integer.value[0] = a5_get_sif_rate(a, mc->reg);
	mutex_unlock(&a->lock);
	return 0;
}

static int a5_sif_rate_put(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct a5 *a = snd_soc_component_get_drvdata(snd_soc_kcontrol_component(k));
	struct soc_mixer_control *mc = (void *)k->private_value;
	long v = u->value.integer.value[0];
	int ret;

	if (v < 8000 || v > 384000)
		return -EINVAL;
	mutex_lock(&a->lock);
	ret = a5_sif_rate_ipc(a, v, mc->reg);
	mutex_unlock(&a->lock);
	return ret;
}

static int a5_sif_width_get(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct a5 *a = snd_soc_component_get_drvdata(snd_soc_kcontrol_component(k));
	struct soc_mixer_control *mc = (void *)k->private_value;

	mutex_lock(&a->lock);
	u->value.integer.value[0] = snd_pcm_format_width(a5_get_sif_format(a, mc->reg));
	mutex_unlock(&a->lock);
	return 0;
}

static int a5_sif_width_put(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct a5 *a = snd_soc_component_get_drvdata(snd_soc_kcontrol_component(k));
	struct soc_mixer_control *mc = (void *)k->private_value;
	long v = u->value.integer.value[0];
	int ret;

	if (v != 16 && v != 24 && v != 32)
		return -EINVAL;
	mutex_lock(&a->lock);
	ret = a5_sif_format_ipc(a, a5_width_to_format(v),
				a->sif_channels[a5_sif_idx(mc->reg)], mc->reg);
	mutex_unlock(&a->lock);
	return ret;
}

static int a5_sif_rate_min_get(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct a5 *a = snd_soc_component_get_drvdata(snd_soc_kcontrol_component(k));
	struct soc_mixer_control *mc = (void *)k->private_value;

	u->value.integer.value[0] = READ_ONCE(a->sif_rate_min[a5_sif_idx(mc->reg)]);
	return 0;
}

static int a5_sif_rate_min_put(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct a5 *a = snd_soc_component_get_drvdata(snd_soc_kcontrol_component(k));
	struct soc_mixer_control *mc = (void *)k->private_value;
	long v = u->value.integer.value[0];

	if (v < 8000 || v > 384000)
		return -EINVAL;
	mutex_lock(&a->lock);
	a->sif_rate_min[a5_sif_idx(mc->reg)] = v;
	mutex_unlock(&a->lock);
	return 0;
}

static int a5_sif_width_min_get(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct a5 *a = snd_soc_component_get_drvdata(snd_soc_kcontrol_component(k));
	struct soc_mixer_control *mc = (void *)k->private_value;

	u->value.integer.value[0] =
		snd_pcm_format_width(READ_ONCE(a->sif_format_min[a5_sif_idx(mc->reg)]));
	return 0;
}

static int a5_sif_width_min_put(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct a5 *a = snd_soc_component_get_drvdata(snd_soc_kcontrol_component(k));
	struct soc_mixer_control *mc = (void *)k->private_value;
	long v = u->value.integer.value[0];

	if (v != 16 && v != 24 && v != 32)
		return -EINVAL;
	mutex_lock(&a->lock);
	a->sif_format_min[a5_sif_idx(mc->reg)] = a5_width_to_format(v);
	mutex_unlock(&a->lock);
	return 0;
}

static int a5_auto_config_get(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct a5 *a = snd_soc_component_get_drvdata(snd_soc_kcontrol_component(k));
	struct soc_mixer_control *mc = (void *)k->private_value;

	u->value.integer.value[0] = READ_ONCE(a->sif_auto_config[a5_sif_idx(mc->reg)]);
	return 0;
}

static int a5_auto_config_put(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct a5 *a = snd_soc_component_get_drvdata(snd_soc_kcontrol_component(k));
	struct soc_mixer_control *mc = (void *)k->private_value;

	mutex_lock(&a->lock);
	a->sif_auto_config[a5_sif_idx(mc->reg)] = !!u->value.integer.value[0];
	mutex_unlock(&a->lock);
	return 0;
}

static int a5_erap_get(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct a5 *a = snd_soc_component_get_drvdata(snd_soc_kcontrol_component(k));
	struct soc_mixer_control *mc = (void *)k->private_value;

	u->value.integer.value[0] = READ_ONCE(a->erap_status[mc->reg]);
	return 0;
}

/* 4.9 abox_erap_handler_put_ipc() */
static int a5_erap_ipc(struct a5 *a, unsigned int type, unsigned int val)
{
	struct a5_msg m = { .ipcid = IPC_ERAP,
			    .msgtype = val ? REALTIME_OPEN : REALTIME_CLOSE };

	m.p[0] = type;
	m.p[1] = 0;
	m.p[2] = val;
	a->erap_status[type] = val;
	return a5_cfg_ipc(a, &m);
}

static int a5_erap_put(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct a5 *a = snd_soc_component_get_drvdata(snd_soc_kcontrol_component(k));
	struct soc_mixer_control *mc = (void *)k->private_value;
	long v = u->value.integer.value[0];
	int ret;

	if (v < 0 || v > 2)
		return -EINVAL;
	/* VI sensing is the amp I/V feedback for DSM (speaker protection, G5) */
	if (mc->reg == ERAP_VI_SENSE && v) {
		crownlte_a5_speaker_route_dropped(a->dev, "ABOX VI Sensing on");
		return -EPERM;
	}
	mutex_lock(&a->lock);
	ret = a5_erap_ipc(a, mc->reg, v);
	mutex_unlock(&a->lock);
	return ret;
}

static const char * const a5_audio_mode_texts[] = {
	"NORMAL", "RINGTONE", "IN_CALL", "IN_COMMUNICATION", "IN_VIDEOCALL",
};
static const unsigned int a5_audio_mode_values[] = { 0, 1, 2, 3, 4 };
static SOC_VALUE_ENUM_SINGLE_DECL(a5_audio_mode_enum, SND_SOC_NOPM, 0, 0,
				  a5_audio_mode_texts, a5_audio_mode_values);

static const char * const a5_sound_type_texts[] = {
	"VOICE", "SPEAKER", "HEADSET", "BTVOICE", "USB",
};
static const unsigned int a5_sound_type_values[] = { 1, 2, 3, 4, 5 };
static SOC_VALUE_ENUM_SINGLE_DECL(a5_sound_type_enum, SND_SOC_NOPM, 0, 0,
				  a5_sound_type_texts, a5_sound_type_values);

static int a5_mode_get(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct a5 *a = snd_soc_component_get_drvdata(snd_soc_kcontrol_component(k));
	struct soc_enum *e = (void *)k->private_value;
	unsigned int v = e == &a5_audio_mode_enum ? READ_ONCE(a->audio_mode) :
			 READ_ONCE(a->sound_type);

	u->value.enumerated.item[0] = snd_soc_enum_val_to_item(e, v);
	return 0;
}

/* 4.9 abox_audio_mode_put_ipc() / abox_sound_type_put_ipc() */
static int a5_mode_put(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct a5 *a = snd_soc_component_get_drvdata(snd_soc_kcontrol_component(k));
	struct soc_enum *e = (void *)k->private_value;
	bool mode = e == &a5_audio_mode_enum;
	struct a5_msg m = { .ipcid = IPC_SYSTEM,
			    .msgtype = mode ? ABOX_SET_MODE : ABOX_SET_TYPE };
	unsigned int item = u->value.enumerated.item[0];
	int ret;

	if (item >= e->items)
		return -EINVAL;
	m.p[0] = snd_soc_enum_item_to_val(e, item);
	mutex_lock(&a->lock);
	if (mode)
		a->audio_mode = m.p[0];
	else
		a->sound_type = m.p[0];
	ret = a5_cfg_ipc(a, &m);
	mutex_unlock(&a->lock);
	return ret;
}

/* 4.9 "Tickle" woke a suspended ABOX; the A5 service never suspends it */
static int a5_tickle_get(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	u->value.integer.value[0] = 0;
	return 0;
}

static int a5_tickle_put(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	return 0;
}

/* 4.9 abox_rdma_vol_factor_get/put (RDMA3 VOL_FACTOR, 24 bit) */
#define DMA_VOL_FACTOR_MAX_STEPS	0xffffff
static int a5_vol_factor_get(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct a5 *a = snd_soc_component_get_drvdata(snd_soc_kcontrol_component(k));

	u->value.integer.value[0] = READ_ONCE(a->vol_factor3);
	return 0;
}

static int a5_vol_factor_put(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct a5 *a = snd_soc_component_get_drvdata(snd_soc_kcontrol_component(k));
	long v = u->value.integer.value[0];
	int ret;

	if (v < 0 || v > DMA_VOL_FACTOR_MAX_STEPS)
		return -EINVAL;
	mutex_lock(&a->lock);
	ret = a->svc_up ? exynos9810_abox_svc_sfr_update(a->abox, ABOX_RDMA_VOL_FACTOR3,
							 GENMASK(23, 0), v) : 0;
	if (!ret) {
		WRITE_ONCE(a->vol_factor3, v);
		a->vol_factor3_set = true;	/* replayed by start_work */
	}
	mutex_unlock(&a->lock);
	return ret;
}
static const DECLARE_TLV_DB_LINEAR(a5_vol_factor_gain, 0, 0);

#define A5_SIF_CTL(xname, msg, min, max, get, put) \
	SOC_SINGLE_EXT(xname, msg, min, max, 0, get, put)

static const struct snd_kcontrol_new a5_controls[] = {
	A5_SIF_CTL("Sampling Rate Mixer", SET_MIXER_SAMPLE_RATE, 8000, 384000, a5_sif_rate_get, a5_sif_rate_put),
	A5_SIF_CTL("Sampling Rate Out1", SET_OUT1_SAMPLE_RATE, 8000, 384000, a5_sif_rate_get, a5_sif_rate_put),
	A5_SIF_CTL("Sampling Rate Out2", SET_OUT2_SAMPLE_RATE, 8000, 384000, a5_sif_rate_get, a5_sif_rate_put),
	A5_SIF_CTL("Sampling Rate Recp", SET_RECP_SAMPLE_RATE, 8000, 384000, a5_sif_rate_get, a5_sif_rate_put),
	A5_SIF_CTL("Sampling Rate Inmux0", SET_INMUX0_SAMPLE_RATE, 8000, 384000, a5_sif_rate_get, a5_sif_rate_put),
	A5_SIF_CTL("Sampling Rate Inmux1", SET_INMUX1_SAMPLE_RATE, 8000, 384000, a5_sif_rate_get, a5_sif_rate_put),
	A5_SIF_CTL("Sampling Rate Inmux2", SET_INMUX2_SAMPLE_RATE, 8000, 384000, a5_sif_rate_get, a5_sif_rate_put),
	A5_SIF_CTL("Sampling Rate Inmux3", SET_INMUX3_SAMPLE_RATE, 8000, 384000, a5_sif_rate_get, a5_sif_rate_put),
	A5_SIF_CTL("Sampling Rate Inmux4", SET_INMUX4_SAMPLE_RATE, 8000, 384000, a5_sif_rate_get, a5_sif_rate_put),
	A5_SIF_CTL("Bit Width Mixer", SET_MIXER_FORMAT, 16, 32, a5_sif_width_get, a5_sif_width_put),
	A5_SIF_CTL("Bit Width Out1", SET_OUT1_FORMAT, 16, 32, a5_sif_width_get, a5_sif_width_put),
	A5_SIF_CTL("Bit Width Out2", SET_OUT2_FORMAT, 16, 32, a5_sif_width_get, a5_sif_width_put),
	A5_SIF_CTL("Bit Width Recp", SET_RECP_FORMAT, 16, 32, a5_sif_width_get, a5_sif_width_put),
	A5_SIF_CTL("Bit Width Inmux0", SET_INMUX0_FORMAT, 16, 32, a5_sif_width_get, a5_sif_width_put),
	A5_SIF_CTL("Bit Width Inmux1", SET_INMUX1_FORMAT, 16, 32, a5_sif_width_get, a5_sif_width_put),
	A5_SIF_CTL("Bit Width Inmux2", SET_INMUX2_FORMAT, 16, 32, a5_sif_width_get, a5_sif_width_put),
	A5_SIF_CTL("Bit Width Inmux3", SET_INMUX3_FORMAT, 16, 32, a5_sif_width_get, a5_sif_width_put),
	A5_SIF_CTL("Bit Width Inmux4", SET_INMUX4_FORMAT, 16, 32, a5_sif_width_get, a5_sif_width_put),
	A5_SIF_CTL("Sampling Rate Mixer Min", SET_MIXER_SAMPLE_RATE, 8000, 384000, a5_sif_rate_min_get, a5_sif_rate_min_put),
	A5_SIF_CTL("Sampling Rate Out1 Min", SET_OUT1_SAMPLE_RATE, 8000, 384000, a5_sif_rate_min_get, a5_sif_rate_min_put),
	A5_SIF_CTL("Sampling Rate Out2 Min", SET_OUT2_SAMPLE_RATE, 8000, 384000, a5_sif_rate_min_get, a5_sif_rate_min_put),
	A5_SIF_CTL("Sampling Rate Recp Min", SET_RECP_SAMPLE_RATE, 8000, 384000, a5_sif_rate_min_get, a5_sif_rate_min_put),
	A5_SIF_CTL("Sampling Rate Inmux0 Min", SET_INMUX0_SAMPLE_RATE, 8000, 384000, a5_sif_rate_min_get, a5_sif_rate_min_put),
	A5_SIF_CTL("Sampling Rate Inmux1 Min", SET_INMUX1_SAMPLE_RATE, 8000, 384000, a5_sif_rate_min_get, a5_sif_rate_min_put),
	A5_SIF_CTL("Sampling Rate Inmux2 Min", SET_INMUX2_SAMPLE_RATE, 8000, 384000, a5_sif_rate_min_get, a5_sif_rate_min_put),
	A5_SIF_CTL("Sampling Rate Inmux3 Min", SET_INMUX3_SAMPLE_RATE, 8000, 384000, a5_sif_rate_min_get, a5_sif_rate_min_put),
	A5_SIF_CTL("Sampling Rate Inmux4 Min", SET_INMUX4_SAMPLE_RATE, 8000, 384000, a5_sif_rate_min_get, a5_sif_rate_min_put),
	A5_SIF_CTL("Bit Width Mixer Min", SET_MIXER_FORMAT, 16, 32, a5_sif_width_min_get, a5_sif_width_min_put),
	A5_SIF_CTL("Bit Width Out1 Min", SET_OUT1_FORMAT, 16, 32, a5_sif_width_min_get, a5_sif_width_min_put),
	A5_SIF_CTL("Bit Width Out2 Min", SET_OUT2_FORMAT, 16, 32, a5_sif_width_min_get, a5_sif_width_min_put),
	A5_SIF_CTL("Bit Width Recp Min", SET_RECP_FORMAT, 16, 32, a5_sif_width_min_get, a5_sif_width_min_put),
	A5_SIF_CTL("Bit Width Inmux0 Min", SET_INMUX0_FORMAT, 16, 32, a5_sif_width_min_get, a5_sif_width_min_put),
	A5_SIF_CTL("Bit Width Inmux1 Min", SET_INMUX1_FORMAT, 16, 32, a5_sif_width_min_get, a5_sif_width_min_put),
	A5_SIF_CTL("Bit Width Inmux2 Min", SET_INMUX2_FORMAT, 16, 32, a5_sif_width_min_get, a5_sif_width_min_put),
	A5_SIF_CTL("Bit Width Inmux3 Min", SET_INMUX3_FORMAT, 16, 32, a5_sif_width_min_get, a5_sif_width_min_put),
	A5_SIF_CTL("Bit Width Inmux4 Min", SET_INMUX4_FORMAT, 16, 32, a5_sif_width_min_get, a5_sif_width_min_put),
	A5_SIF_CTL("Auto Config Mixer", SET_MIXER_SAMPLE_RATE, 0, 1, a5_auto_config_get, a5_auto_config_put),
	A5_SIF_CTL("Auto Config Out1", SET_OUT1_SAMPLE_RATE, 0, 1, a5_auto_config_get, a5_auto_config_put),
	A5_SIF_CTL("Auto Config Out2", SET_OUT2_SAMPLE_RATE, 0, 1, a5_auto_config_get, a5_auto_config_put),
	A5_SIF_CTL("Auto Config Recp", SET_RECP_SAMPLE_RATE, 0, 1, a5_auto_config_get, a5_auto_config_put),
	A5_SIF_CTL("Auto Config Inmux0", SET_INMUX0_SAMPLE_RATE, 0, 1, a5_auto_config_get, a5_auto_config_put),
	A5_SIF_CTL("Auto Config Inmux1", SET_INMUX1_SAMPLE_RATE, 0, 1, a5_auto_config_get, a5_auto_config_put),
	A5_SIF_CTL("Auto Config Inmux2", SET_INMUX2_SAMPLE_RATE, 0, 1, a5_auto_config_get, a5_auto_config_put),
	A5_SIF_CTL("Auto Config Inmux3", SET_INMUX3_SAMPLE_RATE, 0, 1, a5_auto_config_get, a5_auto_config_put),
	A5_SIF_CTL("Auto Config Inmux4", SET_INMUX4_SAMPLE_RATE, 0, 1, a5_auto_config_get, a5_auto_config_put),
	SOC_SINGLE_EXT("Echo Cancellation", ERAP_ECHO_CANCEL, 0, 2, 0, a5_erap_get, a5_erap_put),
	SOC_SINGLE_EXT("VI Sensing", ERAP_VI_SENSE, 0, 2, 0, a5_erap_get, a5_erap_put),
	SOC_VALUE_ENUM_EXT("Audio Mode", a5_audio_mode_enum, a5_mode_get, a5_mode_put),
	SOC_VALUE_ENUM_EXT("Sound Type", a5_sound_type_enum, a5_mode_get, a5_mode_put),
	SOC_SINGLE_EXT("Tickle", 0, 0, 1, 0, a5_tickle_get, a5_tickle_put),
	SOC_SINGLE_EXT_TLV("RDMA VOL FACTOR3", 3, 0, DMA_VOL_FACTOR_MAX_STEPS, 0,
			   a5_vol_factor_get, a5_vol_factor_put, a5_vol_factor_gain),
};

/* ---- UAIF config controls (4.9 abox_if_controls: "UAIFn width/channel/rate") */

enum { IF_WIDTH, IF_CHANNEL, IF_RATE };

static int a5_if_get(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct a5 *a = snd_soc_component_get_drvdata(snd_soc_kcontrol_component(k));
	struct soc_mixer_control *mc = (void *)k->private_value;
	struct a5_uaif *f = &a->uaif[mc->shift];

	u->value.integer.value[0] = mc->reg == IF_WIDTH ? f->width :
				    mc->reg == IF_CHANNEL ? f->channels : f->rate;
	return 0;
}

static int a5_if_put(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct a5 *a = snd_soc_component_get_drvdata(snd_soc_kcontrol_component(k));
	struct soc_mixer_control *mc = (void *)k->private_value;
	struct a5_uaif *f = &a->uaif[mc->shift];
	long v = u->value.integer.value[0];

	if (v < mc->min || v > mc->max)
		return -EINVAL;
	/* the codec links (UAIF0 AIF1, UAIF2 AIF3): stereo I2S only (Sol R1 A5 S8) */
	if (mc->reg == IF_CHANNEL && (mc->shift == 0 || mc->shift == 2) && v != 2)
		return -EINVAL;
	mutex_lock(&a->lock);
	if (mc->reg == IF_WIDTH)
		f->width = v;
	else if (mc->reg == IF_CHANNEL)
		f->channels = v;
	else
		f->rate = v;
	mutex_unlock(&a->lock);
	return 0;
}

/* shift = UAIF index */
#define A5_IF_CTLS(n) \
	SOC_SINGLE_EXT("UAIF" #n " width", IF_WIDTH, n, 32, 0, a5_if_get, a5_if_put), \
	SOC_SINGLE_EXT("UAIF" #n " channel", IF_CHANNEL, n, 8, 0, a5_if_get, a5_if_put), \
	SOC_SINGLE_EXT("UAIF" #n " rate", IF_RATE, n, 384000, 0, a5_if_get, a5_if_put)

static const struct snd_kcontrol_new a5_if_controls[] = {
	A5_IF_CTLS(0), A5_IF_CTLS(1), A5_IF_CTLS(2), A5_IF_CTLS(3),
};

/* ---- DAPM (4.9 abox_cmpnt_dapm_widgets/routes) ------------------------- */

/* the speaker gate on the UAIF muxes that lead to the amps (or nowhere known) */
static int a5_uaif_spk_put(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct snd_soc_component *c = snd_soc_dapm_kcontrol_component(k);

	if (u->value.enumerated.item[0] != 0) {	/* only RESERVED */
		crownlte_a5_speaker_route_dropped(c->dev, k->id.name);
		return -EPERM;
	}
	return snd_soc_dapm_put_enum_double(k, u);
}

static const char * const spus_inx_texts[] = { "RDMA", "SIFSM" };
static const char * const asrc_texts[] = { "Off", "On" };
static const char * const spus_outx_texts[] = { "SIFS1", "SIFS0", "SIFS2" };

#define A5_SPUS_CH(x) \
static SOC_ENUM_SINGLE_DECL(spus_in##x##_enum, ABOX_SPUS_CTRL0, SRC_IN_L(x), spus_inx_texts); \
static const struct snd_kcontrol_new spus_in##x##_ctl = SOC_DAPM_ENUM("MUX", spus_in##x##_enum); \
static SOC_ENUM_SINGLE_DECL(spus_asrc##x##_enum, ABOX_SPUS_CTRL0, SRC_ASRC_L(x), asrc_texts); \
static const struct snd_kcontrol_new spus_asrc##x##_ctl = SOC_DAPM_ENUM("ASRC", spus_asrc##x##_enum); \
static SOC_ENUM_SINGLE_DECL(spus_out##x##_enum, ABOX_SPUS_CTRL0, SRC_OUT_L(x), spus_outx_texts); \
static const struct snd_kcontrol_new spus_out##x##_ctl = SOC_DAPM_ENUM("DEMUX", spus_out##x##_enum)

A5_SPUS_CH(0); A5_SPUS_CH(1); A5_SPUS_CH(2); A5_SPUS_CH(3);
A5_SPUS_CH(4); A5_SPUS_CH(5); A5_SPUS_CH(6); A5_SPUS_CH(7);

static const char * const spusm_texts[] = {
	"RESERVED", "RESERVED", "RESERVED", "RESERVED",
	"RESERVED", "RESERVED", "RESERVED", "RESERVED",
	"UAIF0", "UAIF1", "UAIF2", "UAIF3", "UAIF4",
};
static SOC_ENUM_SINGLE_DECL(spusm_enum, ABOX_ROUTE_CTRL1, ROUTE_SPUSM_L, spusm_texts);
static const struct snd_kcontrol_new spusm_ctl = SOC_DAPM_ENUM("MUX", spusm_enum);

static const char * const sifsx_texts[] = {
	"SPUS OUT0", "SPUS OUT1", "SPUS OUT2", "SPUS OUT3",
	"SPUS OUT4", "SPUS OUT5", "SPUS OUT6", "SPUS OUT7",
};
static SOC_ENUM_SINGLE_DECL(sifs1_enum, ABOX_SPUS_CTRL1, SIFS_OUT1_SEL_L, sifsx_texts);
static const struct snd_kcontrol_new sifs1_ctl = SOC_DAPM_ENUM("MUX", sifs1_enum);
static SOC_ENUM_SINGLE_DECL(sifs2_enum, ABOX_SPUS_CTRL1, SIFS_OUT2_SEL_L, sifsx_texts);
static const struct snd_kcontrol_new sifs2_ctl = SOC_DAPM_ENUM("MUX", sifs2_enum);

static const char * const sifsm_texts[] = {
	"SPUS IN0", "SPUS IN1", "SPUS IN2", "SPUS IN3",
	"SPUS IN4", "SPUS IN5", "SPUS IN6", "SPUS IN7",
};
static SOC_ENUM_SINGLE_DECL(sifsm_enum, ABOX_SPUS_CTRL1, SIFM_IN_SEL_L, sifsm_texts);
static const struct snd_kcontrol_new sifsm_ctl = SOC_DAPM_ENUM("DEMUX", sifsm_enum);

static const char * const uaif_spkx_texts[] = {
	"RESERVED", "SIFS0", "SIFS1", "SIFS2",
	"RESERVED", "RESERVED", "RESERVED", "RESERVED",
	"RESERVED", "RESERVED", "RESERVED", "RESERVED",
	"SIFMS",
};
#define A5_UAIF_SPK(x, put) \
static SOC_ENUM_SINGLE_DECL(uaif##x##_spk_enum, ABOX_ROUTE_CTRL0, ROUTE_UAIF_SPK_L(x), \
			    uaif_spkx_texts); \
static const struct snd_kcontrol_new uaif##x##_spk_ctl = \
	SOC_DAPM_ENUM_EXT("MUX", uaif##x##_spk_enum, snd_soc_dapm_get_enum_double, put)
A5_UAIF_SPK(0, snd_soc_dapm_put_enum_double);
A5_UAIF_SPK(1, a5_uaif_spk_put);	/* UAIF1 = the MAX98512 pair */
A5_UAIF_SPK(2, snd_soc_dapm_put_enum_double);
A5_UAIF_SPK(3, snd_soc_dapm_put_enum_double);
A5_UAIF_SPK(4, a5_uaif_spk_put);	/* no UAIF4 on crownlte */

static const char * const dsif_spk_texts[] = { "RESERVED", "RESERVED", "SIFS1", "SIFS2" };
static SOC_ENUM_SINGLE_DECL(dsif_spk_enum, ABOX_ROUTE_CTRL0, ROUTE_DSIF_L, dsif_spk_texts);
static const struct snd_kcontrol_new dsif_spk_ctl = SOC_DAPM_ENUM("MUX", dsif_spk_enum);

static const char * const rsrcx_texts[] = {
	"RESERVED", "SIFS0", "SIFS1", "SIFS2",
	"RESERVED", "RESERVED", "RESERVED", "RESERVED",
	"NSRC0", "NSRC1", "NSRC2", "NSRC3",
};
static SOC_ENUM_SINGLE_DECL(rsrc0_enum, ABOX_ROUTE_CTRL2, ROUTE_RSRC_L(0), rsrcx_texts);
static const struct snd_kcontrol_new rsrc0_ctl = SOC_DAPM_ENUM("DEMUX", rsrc0_enum);
static SOC_ENUM_SINGLE_DECL(rsrc1_enum, ABOX_ROUTE_CTRL2, ROUTE_RSRC_L(1), rsrcx_texts);
static const struct snd_kcontrol_new rsrc1_ctl = SOC_DAPM_ENUM("DEMUX", rsrc1_enum);

static const char * const nsrcx_texts[] = {
	"RESERVED", "SIFS0", "SIFS1", "SIFS2",
	"RESERVED", "RESERVED", "RESERVED", "RESERVED",
	"UAIF0", "UAIF1", "UAIF2", "UAIF3", "UAIF4",
};
#define A5_NSRC(x) \
static SOC_ENUM_SINGLE_DECL(nsrc##x##_enum, ABOX_ROUTE_CTRL1, ROUTE_NSRC_L(x), nsrcx_texts); \
static const struct snd_kcontrol_new nsrc##x##_ctl = SOC_DAPM_ENUM("DEMUX", nsrc##x##_enum)
A5_NSRC(0); A5_NSRC(1); A5_NSRC(2); A5_NSRC(3);

static const struct snd_kcontrol_new recp_ctls[] = {
	SOC_DAPM_SINGLE("PIFS0", ABOX_SPUM_CTRL1, RECP_SRC_VALID_L, 1, 0),
	SOC_DAPM_SINGLE("PIFS1", ABOX_SPUM_CTRL1, RECP_SRC_VALID_H, 1, 0),
};

static SOC_ENUM_SINGLE_DECL(spum_asrc0_enum, ABOX_SPUM_CTRL0, RSRC_ASRC_L, asrc_texts);
static const struct snd_kcontrol_new spum_asrc0_ctl = SOC_DAPM_ENUM("ASRC", spum_asrc0_enum);
#define A5_SPUM_ASRC(x) \
static SOC_ENUM_SINGLE_DECL(spum_asrc##x##_enum, ABOX_SPUM_CTRL0, NSRC_ASRC_L((x) - 1), \
			    asrc_texts); \
static const struct snd_kcontrol_new spum_asrc##x##_ctl = SOC_DAPM_ENUM("ASRC", spum_asrc##x##_enum)
A5_SPUM_ASRC(1); A5_SPUM_ASRC(2); A5_SPUM_ASRC(3);

static const char * const sifmx_texts[] = { "WDMA", "SIFMS" };
#define A5_SIFM(x) \
static SOC_ENUM_SINGLE_DECL(sifm##x##_enum, ABOX_SPUM_CTRL0, NSRC_OUT_L(x), sifmx_texts); \
static const struct snd_kcontrol_new sifm##x##_ctl = SOC_DAPM_ENUM("DEMUX", sifm##x##_enum)
A5_SIFM(0); A5_SIFM(1); A5_SIFM(2); A5_SIFM(3);

static const char * const sifms_texts[] = { "RESERVED", "SIFM0", "SIFM1", "SIFM2", "SIFM3" };
static SOC_ENUM_SINGLE_DECL(sifms_enum, ABOX_SPUM_CTRL1, SIFMS_OUT_SEL_L, sifms_texts);
static const struct snd_kcontrol_new sifms_ctl = SOC_DAPM_ENUM("MUX", sifms_enum);

/*
 * 4.9 abox_flush_*(): MIXP flushes on both events; the others only when no
 * endpoint is connected any more, which for PRE_PMU/POST_PMD is POST_PMD
 * (snd_soc_dapm_connected_*_ep() is not exported in 6.12).
 */
static int a5_flush_ev(struct snd_soc_dapm_widget *w, struct snd_kcontrol *k, int event,
		       unsigned int reg, unsigned int mask, bool always)
{
	struct snd_soc_component *c = snd_soc_dapm_to_component(w->dapm);

	if (!always && event != SND_SOC_DAPM_POST_PMD)
		return 0;
	dev_dbg(c->dev, "%s: flush\n", w->name);
	return snd_soc_component_update_bits(c, reg, mask, mask) < 0 ? -EIO : 0;
}

#define A5_FLUSH_FN(fn, reg, mask, always) \
static int fn(struct snd_soc_dapm_widget *w, struct snd_kcontrol *k, int event) \
{ \
	return a5_flush_ev(w, k, event, reg, mask, always); \
}
A5_FLUSH_FN(a5_flush_mixp, ABOX_SPUS_CTRL2, SPUS_MIXP_FLUSH, true)
A5_FLUSH_FN(a5_flush_sifm, ABOX_SPUS_CTRL3, SPUS_SIFM_FLUSH, false)
A5_FLUSH_FN(a5_flush_sifs1, ABOX_SPUS_CTRL3, SPUS_SIFS1_FLUSH, false)
A5_FLUSH_FN(a5_flush_sifs2, ABOX_SPUS_CTRL3, SPUS_SIFS2_FLUSH, false)
A5_FLUSH_FN(a5_flush_recp, ABOX_SPUM_CTRL2, SPUM_RECP_FLUSH, false)
A5_FLUSH_FN(a5_flush_sifm0, ABOX_SPUM_CTRL3, SPUM_SIFM_FLUSH(0), false)
A5_FLUSH_FN(a5_flush_sifm1, ABOX_SPUM_CTRL3, SPUM_SIFM_FLUSH(1), false)
A5_FLUSH_FN(a5_flush_sifm2, ABOX_SPUM_CTRL3, SPUM_SIFM_FLUSH(2), false)
A5_FLUSH_FN(a5_flush_sifm3, ABOX_SPUM_CTRL3, SPUM_SIFM_FLUSH(3), false)

#define FLUSH_EVENTS (SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD)

/* 4.9 SND_SOC_DAPM_DEMUX_E (not in 6.12) */
#define A5_DAPM_DEMUX_E(wname, wcontrols, wevent, wflags) \
(struct snd_soc_dapm_widget) { \
	.id = snd_soc_dapm_demux, .name = wname, \
	SND_SOC_DAPM_INIT_REG_VAL(SND_SOC_NOPM, 0, 0), \
	.kcontrol_news = wcontrols, .num_kcontrols = 1, \
	.event = wevent, .event_flags = wflags }

static const struct snd_soc_dapm_widget a5_widgets[] = {
	SND_SOC_DAPM_MUX("SPUSM", SND_SOC_NOPM, 0, 0, &spusm_ctl),
	SND_SOC_DAPM_PGA("SIFSM-SPUS IN0", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_PGA("SIFSM-SPUS IN1", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_PGA("SIFSM-SPUS IN2", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_PGA("SIFSM-SPUS IN3", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_PGA("SIFSM-SPUS IN4", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_PGA("SIFSM-SPUS IN5", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_PGA("SIFSM-SPUS IN6", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_PGA("SIFSM-SPUS IN7", SND_SOC_NOPM, 0, 0, NULL, 0),
	A5_DAPM_DEMUX_E("SIFSM", &sifsm_ctl, a5_flush_sifm, FLUSH_EVENTS),

	SND_SOC_DAPM_MUX("SPUS IN0", SND_SOC_NOPM, 0, 0, &spus_in0_ctl),
	SND_SOC_DAPM_MUX("SPUS IN1", SND_SOC_NOPM, 0, 0, &spus_in1_ctl),
	SND_SOC_DAPM_MUX("SPUS IN2", SND_SOC_NOPM, 0, 0, &spus_in2_ctl),
	SND_SOC_DAPM_MUX("SPUS IN3", SND_SOC_NOPM, 0, 0, &spus_in3_ctl),
	SND_SOC_DAPM_MUX("SPUS IN4", SND_SOC_NOPM, 0, 0, &spus_in4_ctl),
	SND_SOC_DAPM_MUX("SPUS IN5", SND_SOC_NOPM, 0, 0, &spus_in5_ctl),
	SND_SOC_DAPM_MUX("SPUS IN6", SND_SOC_NOPM, 0, 0, &spus_in6_ctl),
	SND_SOC_DAPM_MUX("SPUS IN7", SND_SOC_NOPM, 0, 0, &spus_in7_ctl),
	SND_SOC_DAPM_MUX("SPUS ASRC0", SND_SOC_NOPM, 0, 0, &spus_asrc0_ctl),
	SND_SOC_DAPM_MUX("SPUS ASRC1", SND_SOC_NOPM, 0, 0, &spus_asrc1_ctl),
	SND_SOC_DAPM_MUX("SPUS ASRC2", SND_SOC_NOPM, 0, 0, &spus_asrc2_ctl),
	SND_SOC_DAPM_MUX("SPUS ASRC3", SND_SOC_NOPM, 0, 0, &spus_asrc3_ctl),
	SND_SOC_DAPM_MUX("SPUS ASRC4", SND_SOC_NOPM, 0, 0, &spus_asrc4_ctl),
	SND_SOC_DAPM_MUX("SPUS ASRC5", SND_SOC_NOPM, 0, 0, &spus_asrc5_ctl),
	SND_SOC_DAPM_MUX("SPUS ASRC6", SND_SOC_NOPM, 0, 0, &spus_asrc6_ctl),
	SND_SOC_DAPM_MUX("SPUS ASRC7", SND_SOC_NOPM, 0, 0, &spus_asrc7_ctl),
	SND_SOC_DAPM_DEMUX("SPUS OUT0", SND_SOC_NOPM, 0, 0, &spus_out0_ctl),
	SND_SOC_DAPM_DEMUX("SPUS OUT1", SND_SOC_NOPM, 0, 0, &spus_out1_ctl),
	SND_SOC_DAPM_DEMUX("SPUS OUT2", SND_SOC_NOPM, 0, 0, &spus_out2_ctl),
	SND_SOC_DAPM_DEMUX("SPUS OUT3", SND_SOC_NOPM, 0, 0, &spus_out3_ctl),
	SND_SOC_DAPM_DEMUX("SPUS OUT4", SND_SOC_NOPM, 0, 0, &spus_out4_ctl),
	SND_SOC_DAPM_DEMUX("SPUS OUT5", SND_SOC_NOPM, 0, 0, &spus_out5_ctl),
	SND_SOC_DAPM_DEMUX("SPUS OUT6", SND_SOC_NOPM, 0, 0, &spus_out6_ctl),
	SND_SOC_DAPM_DEMUX("SPUS OUT7", SND_SOC_NOPM, 0, 0, &spus_out7_ctl),

#define A5_OUT_SIFS(o, s) SND_SOC_DAPM_PGA("SPUS OUT" #o "-SIFS" #s, SND_SOC_NOPM, 0, 0, NULL, 0)
	A5_OUT_SIFS(0, 0), A5_OUT_SIFS(1, 0), A5_OUT_SIFS(2, 0), A5_OUT_SIFS(3, 0),
	A5_OUT_SIFS(4, 0), A5_OUT_SIFS(5, 0), A5_OUT_SIFS(6, 0), A5_OUT_SIFS(7, 0),
	A5_OUT_SIFS(0, 1), A5_OUT_SIFS(1, 1), A5_OUT_SIFS(2, 1), A5_OUT_SIFS(3, 1),
	A5_OUT_SIFS(4, 1), A5_OUT_SIFS(5, 1), A5_OUT_SIFS(6, 1), A5_OUT_SIFS(7, 1),
	A5_OUT_SIFS(0, 2), A5_OUT_SIFS(1, 2), A5_OUT_SIFS(2, 2), A5_OUT_SIFS(3, 2),
	A5_OUT_SIFS(4, 2), A5_OUT_SIFS(5, 2), A5_OUT_SIFS(6, 2), A5_OUT_SIFS(7, 2),
	SND_SOC_DAPM_MIXER_E("SIFS0", SND_SOC_NOPM, 0, 0, NULL, 0, a5_flush_mixp, FLUSH_EVENTS),
	SND_SOC_DAPM_MUX_E("SIFS1", SND_SOC_NOPM, 0, 0, &sifs1_ctl, a5_flush_sifs1, FLUSH_EVENTS),
	SND_SOC_DAPM_MUX_E("SIFS2", SND_SOC_NOPM, 0, 0, &sifs2_ctl, a5_flush_sifs2, FLUSH_EVENTS),

	SND_SOC_DAPM_MUX("UAIF0 SPK", SND_SOC_NOPM, 0, 0, &uaif0_spk_ctl),
	SND_SOC_DAPM_MUX("UAIF1 SPK", SND_SOC_NOPM, 0, 0, &uaif1_spk_ctl),
	SND_SOC_DAPM_MUX("UAIF2 SPK", SND_SOC_NOPM, 0, 0, &uaif2_spk_ctl),
	SND_SOC_DAPM_MUX("UAIF3 SPK", SND_SOC_NOPM, 0, 0, &uaif3_spk_ctl),
	SND_SOC_DAPM_MUX("UAIF4 SPK", SND_SOC_NOPM, 0, 0, &uaif4_spk_ctl),
	SND_SOC_DAPM_MUX("DSIF SPK", SND_SOC_NOPM, 0, 0, &dsif_spk_ctl),

	SND_SOC_DAPM_MUX("RSRC0", SND_SOC_NOPM, 0, 0, &rsrc0_ctl),
	SND_SOC_DAPM_MUX("RSRC1", SND_SOC_NOPM, 0, 0, &rsrc1_ctl),
	SND_SOC_DAPM_MUX("NSRC0", SND_SOC_NOPM, 0, 0, &nsrc0_ctl),
	SND_SOC_DAPM_MUX("NSRC1", SND_SOC_NOPM, 0, 0, &nsrc1_ctl),
	SND_SOC_DAPM_MUX("NSRC2", SND_SOC_NOPM, 0, 0, &nsrc2_ctl),
	SND_SOC_DAPM_MUX("NSRC3", SND_SOC_NOPM, 0, 0, &nsrc3_ctl),

	SND_SOC_DAPM_PGA("PIFS0", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_PGA("PIFS1", SND_SOC_NOPM, 0, 0, NULL, 0),
	SOC_MIXER_E_ARRAY("RECP", SND_SOC_NOPM, 0, 0, recp_ctls, a5_flush_recp, FLUSH_EVENTS),

	SND_SOC_DAPM_MUX("SPUM ASRC0", SND_SOC_NOPM, 0, 0, &spum_asrc0_ctl),
	SND_SOC_DAPM_MUX("SPUM ASRC1", SND_SOC_NOPM, 0, 0, &spum_asrc1_ctl),
	SND_SOC_DAPM_MUX("SPUM ASRC2", SND_SOC_NOPM, 0, 0, &spum_asrc2_ctl),
	SND_SOC_DAPM_MUX("SPUM ASRC3", SND_SOC_NOPM, 0, 0, &spum_asrc3_ctl),
	A5_DAPM_DEMUX_E("SIFM0", &sifm0_ctl, a5_flush_sifm0, FLUSH_EVENTS),
	A5_DAPM_DEMUX_E("SIFM1", &sifm1_ctl, a5_flush_sifm1, FLUSH_EVENTS),
	A5_DAPM_DEMUX_E("SIFM2", &sifm2_ctl, a5_flush_sifm2, FLUSH_EVENTS),
	A5_DAPM_DEMUX_E("SIFM3", &sifm3_ctl, a5_flush_sifm3, FLUSH_EVENTS),

	SND_SOC_DAPM_PGA("SIFM0-SIFMS", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_PGA("SIFM1-SIFMS", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_PGA("SIFM2-SIFMS", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_PGA("SIFM3-SIFMS", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MUX("SIFMS", SND_SOC_NOPM, 0, 0, &sifms_ctl),
};

#define SPUS_IN_ROUTES(x) \
	{ "SIFSM-SPUS IN" #x, "SPUS IN" #x, "SIFSM" }, \
	{ "SPUS IN" #x, "RDMA", "RDMA" #x " Playback" }, \
	{ "SPUS IN" #x, "SIFSM", "SIFSM-SPUS IN" #x }, \
	{ "SPUS ASRC" #x, "On", "SPUS IN" #x }, \
	{ "SPUS ASRC" #x, "Off", "SPUS IN" #x }, \
	{ "SPUS OUT" #x, NULL, "SPUS ASRC" #x }, \
	{ "SPUS OUT" #x "-SIFS0", "SIFS0", "SPUS OUT" #x }, \
	{ "SPUS OUT" #x "-SIFS1", "SIFS1", "SPUS OUT" #x }, \
	{ "SPUS OUT" #x "-SIFS2", "SIFS2", "SPUS OUT" #x }, \
	{ "SIFS0", NULL, "SPUS OUT" #x "-SIFS0" }, \
	{ "SIFS1", "SPUS OUT" #x, "SPUS OUT" #x "-SIFS1" }, \
	{ "SIFS2", "SPUS OUT" #x, "SPUS OUT" #x "-SIFS2" }

#define UAIF_ROUTES(x) \
	{ "UAIF" #x " SPK", "SIFS0", "SIFS0" }, \
	{ "UAIF" #x " SPK", "SIFS1", "SIFS1" }, \
	{ "UAIF" #x " SPK", "SIFS2", "SIFS2" }, \
	{ "UAIF" #x " SPK", "SIFMS", "SIFMS" }

/* 4.9 abox_register_if() route_base_pla / route_base_cap, per UAIF */
#define UAIF_IF_ROUTES(x) \
	{ "UAIF" #x " Playback", NULL, "UAIF" #x " SPK" }, \
	{ "SPUSM", "UAIF" #x, "UAIF" #x " Capture" }, \
	{ "NSRC0", "UAIF" #x, "UAIF" #x " Capture" }, \
	{ "NSRC1", "UAIF" #x, "UAIF" #x " Capture" }, \
	{ "NSRC2", "UAIF" #x, "UAIF" #x " Capture" }, \
	{ "NSRC3", "UAIF" #x, "UAIF" #x " Capture" }

#define SRC_ROUTES(n) \
	{ n, "SIFS0", "SIFS0 Capture" }, \
	{ n, "SIFS1", "SIFS1 Capture" }, \
	{ n, "SIFS2", "SIFS2 Capture" }

static const struct snd_soc_dapm_route a5_routes[] = {
	{ "SIFSM", NULL, "SPUSM" },
	SPUS_IN_ROUTES(0), SPUS_IN_ROUTES(1), SPUS_IN_ROUTES(2), SPUS_IN_ROUTES(3),
	SPUS_IN_ROUTES(4), SPUS_IN_ROUTES(5), SPUS_IN_ROUTES(6), SPUS_IN_ROUTES(7),
	{ "SIFS0 Playback", NULL, "SIFS0" },
	{ "SIFS1 Playback", NULL, "SIFS1" },
	{ "SIFS2 Playback", NULL, "SIFS2" },
	UAIF_ROUTES(0), UAIF_ROUTES(1), UAIF_ROUTES(2), UAIF_ROUTES(3), UAIF_ROUTES(4),
	{ "DSIF SPK", "SIFS1", "SIFS1" },
	{ "DSIF SPK", "SIFS2", "SIFS2" },
	{ "DSIF Playback", NULL, "DSIF SPK" },
	SRC_ROUTES("RSRC0"),
	{ "RSRC0", "NSRC0", "NSRC0" }, { "RSRC0", "NSRC1", "NSRC1" },
	{ "RSRC0", "NSRC2", "NSRC2" }, { "RSRC0", "NSRC3", "NSRC3" },
	SRC_ROUTES("RSRC1"),
	{ "RSRC1", "NSRC0", "NSRC0" }, { "RSRC1", "NSRC1", "NSRC1" },
	{ "RSRC1", "NSRC2", "NSRC2" }, { "RSRC1", "NSRC3", "NSRC3" },
	SRC_ROUTES("NSRC0"), SRC_ROUTES("NSRC1"), SRC_ROUTES("NSRC2"), SRC_ROUTES("NSRC3"),
	UAIF_IF_ROUTES(0), UAIF_IF_ROUTES(1), UAIF_IF_ROUTES(2), UAIF_IF_ROUTES(3),
	{ "PIFS0", NULL, "RSRC0" },
	{ "PIFS1", NULL, "RSRC1" },
	{ "RECP", "PIFS0", "PIFS0" },
	{ "RECP", "PIFS1", "PIFS1" },
	{ "SPUM ASRC0", "On", "RECP" }, { "SPUM ASRC0", "Off", "RECP" },
	{ "SPUM ASRC1", "On", "NSRC0" }, { "SPUM ASRC1", "Off", "NSRC0" },
	{ "SPUM ASRC2", "On", "NSRC1" }, { "SPUM ASRC2", "Off", "NSRC1" },
	{ "SPUM ASRC3", "On", "NSRC2" }, { "SPUM ASRC3", "Off", "NSRC2" },
	{ "SIFM0", NULL, "SPUM ASRC1" },
	{ "SIFM1", NULL, "SPUM ASRC2" },
	{ "SIFM2", NULL, "SPUM ASRC3" },
	{ "SIFM3", NULL, "NSRC3" },
	{ "SIFM0-SIFMS", "SIFMS", "SIFM0" },
	{ "SIFM1-SIFMS", "SIFMS", "SIFM1" },
	{ "SIFM2-SIFMS", "SIFMS", "SIFM2" },
	{ "SIFM3-SIFMS", "SIFMS", "SIFM3" },
	{ "SIFMS", "SIFM0", "SIFM0-SIFMS" },
	{ "SIFMS", "SIFM1", "SIFM1-SIFMS" },
	{ "SIFMS", "SIFM2", "SIFM2-SIFMS" },
	{ "SIFMS", "SIFM3", "SIFM3-SIFMS" },
	{ "WDMA0 Capture", NULL, "SPUM ASRC0" },
	{ "WDMA1 Capture", "WDMA", "SIFM0" },
	{ "WDMA2 Capture", "WDMA", "SIFM1" },
	{ "WDMA3 Capture", "WDMA", "SIFM2" },
	{ "WDMA4 Capture", "WDMA", "SIFM3" },
};

/* ---- firmware component controls (4.9 abox_register_component*) -------- */

static bool a5_fw_ctl_gated(const char *desc, const char *ctl)
{
	/* the amp DSM (speaker protection): only its 4.9/HAL default 0 (G5) */
	return !strcmp(desc, "ERAP info") &&
	       (!strcmp(ctl, "DSM On") || !strcmp(ctl, "Bypass On"));
}

/*
 * A5b R1: the firmware components the Lineage mixer_paths uses, as the
 * shipped firmware describes them (vendor calliope_dram.bin sha256
 * 2c26b1c4..., ABOX_COMPONENT_DESCRIPTIOR at 0x17c770 "ERAP info", 0x17eff0
 * "OEM", 0x17f170 "Speech", 0x17c5c4 "PCM ext"; id, count, min, max of
 * every control). 4.9 itself had no static list: it added what the
 * firmware reported. Registered at card registration as placeholders; a
 * report that differs from this table replaces them (removed, the
 * reported controls added late).
 */
struct a5_fw_pre_ctl {
	u32 id;
	const char *name;
	u32 count;
	s32 min, max;
};

static const struct a5_fw_pre_ctl a5_pre_erap[] = {
	{ 0x02, "DSM On", 1, 0, 1 }, { 0x0a, "Bypass On", 1, 0, 1 },
	{ 0x0b, "Mute Primary", 1, 0, 1 }, { 0x03, "FM Radio On", 1, 0, 1 },
	{ 0x04, "USB On", 1, 0, 1 }, { 0x14, "A2DP Offload On", 1, 0, 1 },
	{ 0x15, "A2DP PARAM", 9, 0, 255 }, { 0x16, "A2DP DYN PARAM", 1, 0, 1 },
};
static const struct a5_fw_pre_ctl a5_pre_oem[] = {
	{ 1, "NXP Mode", 1, 0, 4 }, { 2, "AP Call type", 1, 0, 85 },
	{ 3, "AP Call BW", 1, 0, 2147483647 }, { 4, "Bargein type", 1, 0, 12 },
	{ 5, "Energyinfo", 1, 0, 2147483647 }, { 6, "Conference", 1, 0, 2 },
	{ 7, "REF LCH MUTE", 1, 0, 2 },
};
static const struct a5_fw_pre_ctl a5_pre_speech[] = {
	{ 1, "DHA data", 14, 0, 255 }, { 2, "Param", 1, 0, 255 }, { 3, "Volume", 1, 0, 255 },
	{ 4, "Antishock", 1, 0, 255 }, { 5, "Update Flag", 1, 0, 255 },
};
static const struct a5_fw_pre_ctl a5_pre_pcmext[] = {
	{ 1, "APCALL BUFFTYPE", 1, 0, 1 }, { 2, "VPCMIN ON", 1, 0, 1 },
};
static const struct {
	u32 id;
	const char *name;
	const struct a5_fw_pre_ctl *ctl;
	unsigned int n;
} a5_fw_pre[A5_NUM_FW_PRE] = {
	{ 0x9, "ERAP info", a5_pre_erap, ARRAY_SIZE(a5_pre_erap) },
	{ 0x1, "OEM", a5_pre_oem, ARRAY_SIZE(a5_pre_oem) },
	{ 0xd5d5, "Speech", a5_pre_speech, ARRAY_SIZE(a5_pre_speech) },
	{ 0x7, "PCM ext", a5_pre_pcmext, ARRAY_SIZE(a5_pre_pcmext) },
};

/*
 * The control serves from its cache (ctl_mutex held): a placeholder until
 * the firmware has its value; int10 r1: a reported control too while its
 * written value waits for the replay (dirty) or the service is down (a
 * never-written reported control has no cached value: it asks the firmware).
 */
static bool a5_fw_ctl_cached(struct a5 *a, struct a5_fw_ctl *c)
{
	if (c->pre)
		return !c->live || !READ_ONCE(a->svc_up) || c->dirty;
	return c->dirty || (c->written && !READ_ONCE(a->svc_up));
}

static int a5_fw_ctl_info(struct snd_kcontrol *k, struct snd_ctl_elem_info *uinfo)
{
	struct a5_fw_ctl *c = (void *)k->private_value;

	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = c->count;
	uinfo->value.integer.min = c->min;
	uinfo->value.integer.max = c->max;
	return 0;
}

static int a5_fw_ctl_get(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct a5_fw_ctl *c = (void *)k->private_value;
	struct a5 *a = c->a;
	struct a5_msg m = { .ipcid = IPC_SYSTEM, .msgtype = ABOX_REQUEST_COMPONENT_CONTROL };
	unsigned long flags;
	u32 seq;
	long left;
	int i, ret;

	m.p[0] = c->desc_id;
	m.p[1] = c->ctl_id;
	mutex_lock(&a->ctl_mutex);
	if (a5_fw_ctl_cached(a, c)) {
		/* A5b R1: last written value (or min) until the firmware has it */
		for (i = 0; i < c->count; i++)
			u->value.integer.value[i] = c->cache[i];
		ret = 0;
		goto out;
	}
	spin_lock_irqsave(&a->comp_lock, flags);
	seq = a->ctl_report_seq;
	spin_unlock_irqrestore(&a->comp_lock, flags);
	ret = a5_ipc(a, &m);
	if (ret)
		goto out;
	left = wait_event_timeout(a->ctl_wait, READ_ONCE(a->ctl_report_seq) != seq,
				  msecs_to_jiffies(A5_FW_CONTROL_WAIT_MS));
	spin_lock_irqsave(&a->comp_lock, flags);
	if (!left || a->ctl_report.p[0] != c->desc_id || a->ctl_report.p[1] != c->ctl_id) {
		ret = -ETIME;
	} else {
		for (i = 0; i < c->count; i++)
			u->value.integer.value[i] = a->ctl_report.p[3 + i];
	}
	spin_unlock_irqrestore(&a->comp_lock, flags);
	if (ret)
		dev_warn_ratelimited(a->dev, A5 "firmware control %s %s: no report within %u ms\n",
				     c->desc_name, c->ctl_name, A5_FW_CONTROL_WAIT_MS);
out:
	mutex_unlock(&a->ctl_mutex);
	return ret;
}

static int a5_fw_ctl_put(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct a5_fw_ctl *c = (void *)k->private_value;
	struct a5 *a = c->a;
	struct a5_msg m = { .ipcid = IPC_SYSTEM, .msgtype = ABOX_UPDATE_COMPONENT_CONTROL };
	int i, ret;

	for (i = 0; i < c->count; i++) {
		long v = u->value.integer.value[i];

		if (v < c->min || v > c->max)
			return -EINVAL;
		if (c->gated && v) {
			crownlte_a5_speaker_route_dropped(a->dev, k->id.name);
			return -EPERM;
		}
	}
	m.p[0] = c->desc_id;
	m.p[1] = c->ctl_id;
	mutex_lock(&a->ctl_mutex);
	if (!c->pre && !READ_ONCE(a->svc_up) && READ_ONCE(a->dead)) {
		mutex_unlock(&a->ctl_mutex);
		return -ENODEV;	/* the service is gone for the boot: nothing to replay to */
	}
	for (i = 0; i < c->count; i++)
		m.p[3 + i] = c->cache[i] = u->value.integer.value[i];
	c->written = true;
	if ((c->pre && !c->live) || !READ_ONCE(a->svc_up)) {
		/* A5b R1 / int10 r1: sent when it goes live or the service is up again */
		c->dirty = true;
		ret = 0;
	} else {
		ret = a5_ipc(a, &m);
		c->dirty = !!ret;	/* kept for the next replay or write */
	}
	mutex_unlock(&a->ctl_mutex);
	return ret;
}

/* one dirty control to the firmware (ctl_mutex held); counted on failure */
static int a5_fw_ctl_replay(struct a5 *a, struct a5_fw_ctl *c)
{
	struct a5_msg m = { .ipcid = IPC_SYSTEM, .msgtype = ABOX_UPDATE_COMPONENT_CONTROL };
	unsigned int k;
	int ret;

	m.p[0] = c->desc_id;
	m.p[1] = c->ctl_id;
	for (k = 0; k < c->count; k++)
		m.p[3 + k] = c->cache[k];
	ret = a5_ipc(a, &m);
	if (ret) {
		a->fw_replay_err++;
		return ret;
	}
	c->dirty = false;
	return 0;
}

/*
 * A5b R1: send every written placeholder value the firmware has not got
 * yet (live ones only). int10 r1: also the reported controls with a value
 * waiting (dirty: written while the service was down, or marked at a system
 * suspend). ctl_mutex held (then comp_mutex: lock order a->lock, ctl_mutex,
 * comp_mutex); the service is running. Returns the first error; failed ones
 * stay dirty (sent again at the next replay or write) and are counted.
 */
static int a5_fw_pre_replay(struct a5 *a)
{
	unsigned int i, j;
	int ret, err = 0;

	lockdep_assert_held(&a->ctl_mutex);
	for (i = 0; i < ARRAY_SIZE(a->pre); i++) {
		struct a5_fw_comp *fc = &a->pre[i];

		for (j = 0; j < fc->nctl; j++) {
			struct a5_fw_ctl *c = &fc->ctl[j];

			if (!c->live || !c->dirty)
				continue;
			ret = a5_fw_ctl_replay(a, c);
			if (ret && !err)
				err = ret;
		}
	}
	mutex_lock(&a->comp_mutex);
	for (i = 0; i < ARRAY_SIZE(a->comp); i++) {
		struct a5_fw_comp *fc = &a->comp[i];

		if (!fc->read || fc->dup || fc->pre_bound)
			continue;
		for (j = 0; j < fc->nctl; j++) {
			struct a5_fw_ctl *c = &fc->ctl[j];

			if (!c->dirty)
				continue;
			ret = a5_fw_ctl_replay(a, c);
			if (ret && !err)
				err = ret;
		}
	}
	mutex_unlock(&a->comp_mutex);
	return err;
}

/*
 * int10 r1: at a system suspend every written control (placeholders that
 * are live, reported controls) waits for the replay at the next start
 * (ctl_mutex held). Returns how many were marked.
 */
static unsigned int a5_fw_mark_written(struct a5 *a)
{
	unsigned int i, j, n = 0;

	lockdep_assert_held(&a->ctl_mutex);
	for (i = 0; i < ARRAY_SIZE(a->pre); i++)
		for (j = 0; j < a->pre[i].nctl; j++)
			if (a->pre[i].ctl[j].written) {
				a->pre[i].ctl[j].dirty = true;
				n++;
			}
	mutex_lock(&a->comp_mutex);
	for (i = 0; i < ARRAY_SIZE(a->comp); i++) {
		struct a5_fw_comp *fc = &a->comp[i];

		if (!fc->read || fc->dup || fc->pre_bound)
			continue;
		for (j = 0; j < fc->nctl; j++)
			if (fc->ctl[j].written) {
				fc->ctl[j].dirty = true;
				n++;
			}
	}
	mutex_unlock(&a->comp_mutex);
	return n;
}

/* A5b R1: the placeholders, built once at probe (devm) */
static int a5_fw_pre_init(struct a5 *a)
{
	unsigned int i, j, k;

	for (i = 0; i < ARRAY_SIZE(a5_fw_pre); i++) {
		struct a5_fw_comp *fc = &a->pre[i];

		fc->ctl = devm_kcalloc(a->dev, a5_fw_pre[i].n, sizeof(*fc->ctl), GFP_KERNEL);
		if (!fc->ctl)
			return -ENOMEM;
		fc->id = a5_fw_pre[i].id;
		strscpy(fc->name, a5_fw_pre[i].name, sizeof(fc->name));
		fc->nctl = a5_fw_pre[i].n;
		fc->read = true;
		for (j = 0; j < fc->nctl; j++) {
			const struct a5_fw_pre_ctl *t = &a5_fw_pre[i].ctl[j];
			struct a5_fw_ctl *c = &fc->ctl[j];

			c->cache = devm_kcalloc(a->dev, t->count, sizeof(int), GFP_KERNEL);
			c->kname = devm_kasprintf(a->dev, GFP_KERNEL, "%s %s", fc->name, t->name);
			if (!c->cache || !c->kname)
				return -ENOMEM;
			c->a = a;
			c->desc_id = fc->id;
			c->ctl_id = t->id;
			strscpy(c->desc_name, fc->name, sizeof(c->desc_name));
			strscpy(c->ctl_name, t->name, sizeof(c->ctl_name));
			c->count = t->count;
			c->min = t->min;
			c->max = t->max;
			c->gated = a5_fw_ctl_gated(c->desc_name, c->ctl_name);
			c->pre = true;
			for (k = 0; k < c->count; k++)
				c->cache[k] = c->min;
		}
	}
	return 0;
}

/* does the reported @fc match placeholder @p exactly? (comp_mutex held) */
static bool a5_fw_pre_same(const struct a5_fw_comp *p, const struct a5_fw_comp *fc)
{
	unsigned int i, j;

	if (p->id != fc->id || p->nctl != fc->nctl)
		return false;
	for (i = 0; i < fc->nctl; i++) {
		const struct a5_fw_ctl *r = &fc->ctl[i];

		for (j = 0; j < p->nctl; j++)
			if (!strcmp(p->ctl[j].ctl_name, r->ctl_name))
				break;
		if (j == p->nctl || p->ctl[j].ctl_id != r->ctl_id ||
		    p->ctl[j].count != r->count || p->ctl[j].min != r->min ||
		    p->ctl[j].max != r->max)
			return false;
	}
	return true;
}

static void a5_fw_ctls_free(struct a5_fw_ctl *ctl, unsigned int n)
{
	unsigned int i;

	if (!ctl)
		return;
	for (i = 0; i < n; i++)
		kfree(ctl[i].cache);
	kfree(ctl);
}

/* devm action for a published component: its controls live until unbind */
static void a5_fw_comp_release(void *data)
{
	struct a5_fw_comp *fc = data;

	a5_fw_ctls_free(fc->ctl, fc->nctl);
	fc->ctl = NULL;
	fc->nctl = 0;
	fc->read = false;
	fc->complete = false;
}

/*
 * Read one reported descriptor from firmware memory (worker context,
 * comp_mutex held). Everything is built in local state and published into
 * @fc only on success, so a failed read is retried from scratch (Sol R1 A5
 * S5).
 */
static int a5_fw_comp_read(struct a5 *a, struct a5_fw_comp *fc)
{
	struct a5_fw_desc_head h;
	struct a5_fw_control *raw = NULL;
	struct a5_fw_ctl *ctl = NULL;
	unsigned int i, n = 0;
	int ret;

	ret = exynos9810_abox_svc_fw_read(a->abox, fc->addr, &h, sizeof(h));
	if (ret)
		return ret;
	h.name[15] = 0;
	if (!h.control_count || h.control_count > A5_MAX_FW_CONTROLS) {
		dev_err(a->dev, A5 "firmware component %#x \"%s\": %u controls, ignored\n",
			fc->addr, h.name, h.control_count);
		return -EINVAL;
	}
	raw = kcalloc(h.control_count, sizeof(*raw), GFP_KERNEL);
	ctl = kcalloc(h.control_count, sizeof(*ctl), GFP_KERNEL);
	if (!raw || !ctl) {
		ret = -ENOMEM;
		goto fail;
	}
	ret = exynos9810_abox_svc_fw_read(a->abox, fc->addr + sizeof(h), raw,
					  h.control_count * sizeof(*raw));
	if (ret)
		goto fail;
	for (i = 0; i < h.control_count; i++) {
		struct a5_fw_ctl *c = &ctl[n];

		raw[i].name[15] = 0;
		if (!raw[i].count || raw[i].count > A5_BUNDLE_WORDS - 3 ||
		    raw[i].count > ARRAY_SIZE(((struct snd_ctl_elem_value *)0)->value.integer.value) ||
		    raw[i].min > raw[i].max) {
			dev_err(a->dev, A5 "firmware control %s %s: count %u range %d..%d, ignored\n",
				h.name, raw[i].name, raw[i].count, raw[i].min, raw[i].max);
			continue;
		}
		c->cache = kcalloc(raw[i].count, sizeof(int), GFP_KERNEL);
		if (!c->cache) {
			ret = -ENOMEM;
			goto fail;
		}
		c->a = a;
		c->desc_id = h.id;
		c->ctl_id = raw[i].id;
		strscpy(c->desc_name, h.name, sizeof(c->desc_name));
		strscpy(c->ctl_name, raw[i].name, sizeof(c->ctl_name));
		c->count = raw[i].count;
		c->min = raw[i].min;
		c->max = raw[i].max;
		c->gated = a5_fw_ctl_gated(c->desc_name, c->ctl_name);
		n++;
	}
	kfree(raw);
	/* publish (fc held nothing: a failed earlier attempt published nothing) */
	fc->id = h.id;
	strscpy(fc->name, h.name, sizeof(fc->name));
	fc->ctl = ctl;
	fc->nctl = n;
	fc->read = true;
	ret = devm_add_action_or_reset(a->dev, a5_fw_comp_release, fc);
	return ret;	/* on error: released, fc reset, retried at the next report */
fail:
	a5_fw_ctls_free(ctl, n);	/* ctl[n].cache is NULL when n failed */
	kfree(raw);
	return ret;
}

/*
 * comp_mutex NOT held: snd_ctl_add() takes the card's controls_rwsem.
 * Adds the controls of @fc that are not on the card yet (a failed name
 * allocation or add is retried at the next report or component probe, Sol
 * R2 A5 S4); returns how many were added now. Only this work changes
 * .kname/.added, and the work never runs concurrently with itself.
 */
static unsigned int a5_fw_comp_register(struct a5 *a, struct snd_soc_component *cmpnt,
					struct a5_fw_comp *fc)
{
	unsigned int i, added = 0, have = 0;
	int ret;

	for (i = 0; i < fc->nctl; i++) {
		struct a5_fw_ctl *c = &fc->ctl[i];
		struct snd_kcontrol_new kc = {
			.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
			.access = SNDRV_CTL_ELEM_ACCESS_READWRITE,
			.info = a5_fw_ctl_info,
			.get = a5_fw_ctl_get,
			.put = a5_fw_ctl_put,
			.private_value = (unsigned long)c,
		};

		if (c->added) {
			have++;
			continue;
		}
		if (!c->kname)
			c->kname = devm_kasprintf(a->dev, GFP_KERNEL, "%s %s", c->desc_name,
						  c->ctl_name);
		if (!c->kname) {
			dev_err_ratelimited(a->dev, A5 "firmware control %s %s: no memory, retried later\n",
					    c->desc_name, c->ctl_name);
			continue;
		}
		kc.name = c->kname;
		ret = snd_soc_add_component_controls(cmpnt, &kc, 1);
		if (ret) {
			dev_err_ratelimited(a->dev, A5 "firmware control \"%s\" not added (%d), retried later\n",
					    c->kname, ret);
			continue;
		}
		c->added = true;
		added++;
	}
	dev_info(a->dev, A5 "firmware component %u \"%s\": %u/%u controls on the card%s\n", fc->id,
		 fc->name, have + added, fc->nctl,
		 fc->nctl && fc->ctl[0].gated ? " (DSM gated)" : "");
	return added;
}

/*
 * 4.9 abox_register_component_work_func(). Phase 1 under comp_mutex: read
 * and publish new descriptors, claim the ones to register. Phase 2 with no
 * driver lock held: add their controls (Sol R1 A5 S4). The component cannot
 * go away in between: a5_cmpnt_remove() cancels this work before it clears
 * cmpnt, and a published descriptor is not changed again until unbind.
 */
/*
 * A5b R1: take the placeholders of @p off the card (no driver lock held:
 * snd_ctl_remove_id() takes controls_rwsem for writing, so no get/put of
 * them is running when it returns; the objects stay, devm).
 */
static void a5_fw_pre_remove(struct snd_soc_component *cmpnt, struct a5_fw_comp *p)
{
	unsigned int j;

	for (j = 0; j < p->nctl; j++) {
		struct a5_fw_ctl *c = &p->ctl[j];
		struct snd_ctl_elem_id id = { .iface = SNDRV_CTL_ELEM_IFACE_MIXER };

		if (!c->added || !cmpnt || !cmpnt->card)
			continue;
		if (cmpnt->name_prefix)
			snprintf(id.name, sizeof(id.name), "%s %s", cmpnt->name_prefix, c->kname);
		else
			strscpy(id.name, c->kname, sizeof(id.name));
		snd_ctl_remove_id(cmpnt->card->snd_card, &id);
		c->added = false;
	}
}

static void a5_comp_work(struct work_struct *w)
{
	struct a5 *a = container_of(w, struct a5, comp_work);
	struct a5_fw_comp *todo[A5_MAX_FW_COMPONENTS];
	struct a5_fw_comp *drop[A5_NUM_FW_PRE];
	struct snd_soc_component *cmpnt;
	unsigned int i, j, n, ntodo = 0, ndrop = 0, added = 0;
	bool bind = false;
	unsigned long flags;

	mutex_lock(&a->comp_mutex);
	spin_lock_irqsave(&a->comp_lock, flags);
	n = a->ncomp;
	spin_unlock_irqrestore(&a->comp_lock, flags);
	cmpnt = a->cmpnt && a->cmpnt->card ? a->cmpnt : NULL;
	for (i = 0; i < n; i++) {
		struct a5_fw_comp *fc = &a->comp[i];

		if (!fc->read) {
			if (a5_fw_comp_read(a, fc))
				continue;
			for (j = 0; j < n; j++)
				if (j != i && a->comp[j].read && !a->comp[j].dup &&
				    !strcmp(a->comp[j].name, fc->name))
					fc->dup = true;	/* same component again */
		}
		/*
		 * A5b R1: its placeholder, if any: bind or give way. Only with
		 * the component on a card (the placeholders exist from then on).
		 */
		if (fc->read && !fc->dup && !fc->pre_checked && cmpnt) {
			fc->pre_checked = true;
			for (j = 0; j < ARRAY_SIZE(a->pre); j++) {
				struct a5_fw_comp *p = &a->pre[j];

				if (p->bound || p->abandoned || strcmp(p->name, fc->name))
					continue;
				if (a5_fw_pre_same(p, fc)) {
					p->bound = true;
					fc->pre_bound = true;
					bind = true;
				} else {
					dev_warn(a->dev, A5 "firmware component \"%s\" differs from the static table: placeholders replaced by the reported controls\n",
						 fc->name);
					p->abandoned = true;
					drop[ndrop++] = p;
				}
				break;
			}
		}
		if (fc->read && !fc->dup && !fc->pre_bound && !fc->complete && cmpnt)
			todo[ntodo++] = fc;
	}
	mutex_unlock(&a->comp_mutex);

	/* placeholders that gave way go before the reported controls are added */
	for (i = 0; i < ndrop; i++)
		a5_fw_pre_remove(cmpnt, drop[i]);

	for (i = 0; i < ntodo; i++)
		added += a5_fw_comp_register(a, cmpnt, todo[i]);

	mutex_lock(&a->comp_mutex);
	a->nctl_registered += added;
	for (i = 0; i < ntodo; i++) {
		struct a5_fw_comp *fc = todo[i];
		bool all = true;

		for (j = 0; j < fc->nctl; j++)
			all &= fc->ctl[j].added;
		fc->complete = all;	/* else retried at the next report */
	}
	mutex_unlock(&a->comp_mutex);

	/* A5b R1: bound placeholders go live; written values reach the firmware */
	if (bind) {
		mutex_lock(&a->ctl_mutex);
		for (i = 0; i < ARRAY_SIZE(a->pre); i++)
			for (j = 0; a->pre[i].bound && j < a->pre[i].nctl; j++)
				a->pre[i].ctl[j].live = true;
		/* else start_work replays them, under ctl_mutex, before svc_up */
		if (READ_ONCE(a->svc_up) && a5_fw_pre_replay(a))
			dev_err(a->dev, A5 "firmware control replay failed: values kept, sent again at the next write\n");
		mutex_unlock(&a->ctl_mutex);
	}
}

unsigned int crownlte_abox_a5_fw_components(unsigned int *controls)
{
	struct a5 *a = READ_ONCE(a5_global);
	unsigned int i, n = 0;

	if (controls)
		*controls = 0;
	if (!a)
		return 0;
	mutex_lock(&a->comp_mutex);
	for (i = 0; i < ARRAY_SIZE(a->comp); i++)
		if (a->comp[i].read && !a->comp[i].dup && a->comp[i].complete &&
		    a->comp[i].nctl)
			n++;
	if (controls)
		*controls = a->nctl_registered;
	/* A5b R1: placeholders bound to a report count as registered */
	for (i = 0; i < ARRAY_SIZE(a->pre); i++) {
		if (!a->pre[i].bound)
			continue;
		n++;
		if (controls)
			*controls += a->pre[i].nctl;
	}
	mutex_unlock(&a->comp_mutex);
	return n;
}
EXPORT_SYMBOL_GPL(crownlte_abox_a5_fw_components);

/* ---- firmware messages (hard IRQ, from the A2 service) ----------------- */

static void a5_period_work(struct work_struct *w)
{
	struct a5_dma *d = container_of(w, struct a5_dma, period_work);

	mutex_lock(&d->sub_mutex);
	if (d->substream && READ_ONCE(d->running))
		snd_pcm_period_elapsed(d->substream);
	mutex_unlock(&d->sub_mutex);
}

static void a5_rx(struct abox_svc_client *client, const void *msg)
{
	struct a5 *a = container_of(client, struct a5, client);
	const struct a5_msg *m = msg;
	struct a5_dma *d = NULL;
	unsigned long flags;
	u32 ch;
	unsigned int i;

	switch (m->ipcid) {
	case IPC_PCMPLAYBACK:
	case IPC_PCMCAPTURE:
		ch = m->p[0];
		if (m->ipcid == IPC_PCMPLAYBACK && ch < A5_NUM_RDMA)
			d = &a->rdma[ch];
		else if (m->ipcid == IPC_PCMCAPTURE && ch < A5_NUM_WDMA)
			d = &a->wdma[ch];
		if (!d) {
			dev_err_ratelimited(a->dev, A5 "pcm message for channel %u\n", ch);
			return;
		}
		if (m->msgtype == PCM_PLTDAI_POINTER) {
			WRITE_ONCE(d->pointer, m->p[1]);
			atomic_inc(&d->periods);
			queue_work(system_highpri_wq, &d->period_work);
		} else if (m->msgtype == PCM_PLTDAI_ACK) {
			WRITE_ONCE(d->ack_enabled, !!m->p[1]);
		} else {
			dev_warn_ratelimited(a->dev, A5 "pcm message %u for %cDMA%u\n",
					     m->msgtype, d->capture ? 'W' : 'R', ch);
		}
		return;
	case IPC_SYSTEM:
		spin_lock_irqsave(&a->comp_lock, flags);
		if (m->msgtype == ABOX_REPORT_COMPONENT) {
			for (i = 0; i < a->ncomp; i++)
				if (a->comp[i].addr == (u32)m->p[0])
					break;
			if (i == a->ncomp && a->ncomp < A5_MAX_FW_COMPONENTS)
				a->comp[a->ncomp++].addr = m->p[0];
			spin_unlock_irqrestore(&a->comp_lock, flags);
			schedule_work(&a->comp_work);
			return;
		}
		if (m->msgtype == ABOX_REPORT_COMPONENT_CONTROL) {
			a->ctl_report = *m;
			a->ctl_report_seq++;
			spin_unlock_irqrestore(&a->comp_lock, flags);
			wake_up(&a->ctl_wait);
			return;
		}
		spin_unlock_irqrestore(&a->comp_lock, flags);
		break;
	default:
		break;
	}
	dev_info_ratelimited(a->dev, A5 "firmware message ipc %u type %#x not handled\n",
			     m->ipcid, m->msgtype);
}

/*
 * The A2 service failed for good (firmware fault, SysMMU hold, failed boot,
 * shutdown): called under the A2 service lock from any context (Sol R1 A5
 * S3). The streams are stopped from process context.
 */
static void a5_svc_failed(struct abox_svc_client *client)
{
	struct a5 *a = container_of(client, struct a5, client);

	WRITE_ONCE(a->dead, true);
	schedule_work(&a->dead_work);
	wake_up_all(&a->ready_wq);	/* int10 r2: waiting opens fail now */
}

/* A5b: the service went RUNNING (A2 service lock held, cannot sleep) */
static void a5_svc_started(struct abox_svc_client *client)
{
	struct a5 *a = container_of(client, struct a5, client);

	mod_delayed_work(system_wq, &a->start_work, 0);
}

/* int10 r1: an open PCM substream (sub_mutex per DMA, no other lock held) */
static bool a5_dma_busy(struct a5 *a)
{
	bool busy = false;
	int i;

	for (i = 0; i < A5_NUM_RDMA + A5_NUM_WDMA; i++) {
		struct a5_dma *d = i < A5_NUM_RDMA ? &a->rdma[i] : &a->wdma[i - A5_NUM_RDMA];

		mutex_lock(&d->sub_mutex);
		busy |= d->substream != NULL;
		mutex_unlock(&d->sub_mutex);
	}
	return busy;
}

/* int10 r1: a UAIF with users (a->lock held) */
static bool a5_uaif_busy(struct a5 *a)
{
	int i;

	lockdep_assert_held(&a->lock);
	for (i = 0; i < A5_NUM_UAIF; i++)
		if (a->uaif[i].users)
			return true;
	return false;
}

/*
 * int10 r1 (Sol R1-S1): system suspend of the A2 service (abox_svc_client
 * .suspend; process context, no A2 lock held). 4.9: an open PCM holds the
 * ABOX runtime PM, so abox_pm_notifier() aborts the suspend; abox_disable()
 * caches the component values (abox_cache_components()) and the register
 * cache (abox_save_register()). Here: -EBUSY while a PCM substream or a
 * UAIF is open. Commit (!@check): svc_up cleared first (opens refused:
 * a5_pcm_open() re-checks under sub_mutex, a5_uaif_startup() under
 * a->lock), then the users are counted; if none, the regmap goes
 * cache-only (DAPM writes kept for the sync), the start attempts start
 * over and every written firmware control waits for the replay. start_work
 * runs again when the service is RUNNING after the resume (started()).
 */
static int a5_svc_suspend(struct abox_svc_client *client, bool check)
{
	struct a5 *a = container_of(client, struct a5, client);
	unsigned int n;
	bool was_up, busy;

	if (check) {
		mutex_lock(&a->lock);
		busy = a5_uaif_busy(a);
		mutex_unlock(&a->lock);
		return busy || a5_dma_busy(a) ? -EBUSY : 0;
	}
	/* no sync/replay running or pending (only started() queues it again) */
	cancel_delayed_work_sync(&a->start_work);
	mutex_lock(&a->lock);
	was_up = a->svc_up;
	WRITE_ONCE(a->svc_up, false);
	busy = a5_uaif_busy(a);
	mutex_unlock(&a->lock);
	if (!busy)
		busy = a5_dma_busy(a);
	if (busy) {
		/* nothing changed: back as it was (values written meanwhile go out now) */
		mutex_lock(&a->lock);
		WRITE_ONCE(a->svc_up, was_up);
		if (was_up) {
			mutex_lock(&a->ctl_mutex);
			if (a5_fw_pre_replay(a))
				dev_err(a->dev, A5 "firmware control replay failed: values kept, sent again at the next write\n");
			mutex_unlock(&a->ctl_mutex);
		}
		mutex_unlock(&a->lock);
		if (!was_up)
			mod_delayed_work(system_wq, &a->start_work, 0);
		else
			wake_up_all(&a->ready_wq);
		return -EBUSY;
	}
	mutex_lock(&a->lock);
	regcache_cache_only(a->regmap, true);
	a->start_tries = 0;
	WRITE_ONCE(a->sync_err, 0);
	mutex_lock(&a->ctl_mutex);
	n = a5_fw_mark_written(a);
	mutex_unlock(&a->ctl_mutex);
	mutex_unlock(&a->lock);
	dev_dbg(a->dev, A5 "system suspend: opens refused, registers cached, %u firmware control value(s) kept for the replay\n",
		n);
	return 0;
}

/*
 * A5b, every time the service goes running (the bring-up, and int10 r1:
 * after every system resume): the cached registers that differ from the
 * 4.9 defaults are written (the service boot started from a pd-aud cycle:
 * reset values), then the config IPCs are replayed (4.9
 * abox_restore_data(): SIF rates and formats, ERAP echo cancel and VI
 * sense (gated: 0), audio mode, sound type), VOL_FACTOR3 if it was set,
 * and the waiting firmware control values. PCM and UAIF opens are refused
 * until this succeeded. int10 r1 (owner rule: no limit ends a function
 * for the boot): a failed attempt is retried with a backoff (1 s doubling
 * to 5 min), never given up while the service runs.
 */
#define A5_START_RETRY_MS	1000
#define A5_START_RETRY_MAX_MS	300000

static unsigned long a5_start_backoff_ms(unsigned int try)
{
	unsigned long ms = A5_START_RETRY_MS;

	while (--try && ms < A5_START_RETRY_MAX_MS)
		ms <<= 1;
	return min_t(unsigned long, ms, A5_START_RETRY_MAX_MS);
}

/* int10 r1 (int8 loglimit rule): one line per start, i.e. per system resume */
static struct crownlte_loglimit a5_start_ll =
	CROWNLTE_LOGLIMIT_INIT("ABOX A5 service starts (cache sync + replay)", 8);

static void a5_start_work(struct work_struct *w)
{
	struct a5 *a = container_of(to_delayed_work(w), struct a5, start_work);
	unsigned int i, try;
	bool retry;
	int ret, err = 0;

	if (READ_ONCE(a->dead) ||
	    exynos9810_abox_svc_state(a->abox, NULL) != ABOX_SVC_RUNNING)
		return;
	mutex_lock(&a->lock);
	if (a->svc_up) {
		mutex_unlock(&a->lock);
		return;
	}
	try = ++a->start_tries;
	regcache_cache_only(a->regmap, false);
	regcache_mark_dirty(a->regmap);
	err = regcache_sync(a->regmap);
	if (err)
		goto fail;
	/* the config IPCs go out now, svc_up is still false (opens refused) */
	a->replaying = true;
	for (i = SET_MIXER_SAMPLE_RATE; i <= SET_INMUX4_SAMPLE_RATE; i++) {
		ret = a5_sif_rate_ipc(a, a->sif_rate[a5_sif_idx(i)], i);
		err = err ?: ret;
	}
	for (i = SET_MIXER_FORMAT; i <= SET_INMUX4_FORMAT; i++) {
		ret = a5_sif_format_ipc(a, a->sif_format[a5_sif_idx(i)],
					a->sif_channels[a5_sif_idx(i)], i);
		err = err ?: ret;
	}
	ret = a5_erap_ipc(a, ERAP_ECHO_CANCEL, a->erap_status[ERAP_ECHO_CANCEL]);
	err = err ?: ret;
	ret = a5_erap_ipc(a, ERAP_VI_SENSE, 0);	/* gated: VI sensing stays off */
	err = err ?: ret;
	{
		struct a5_msg m = { .ipcid = IPC_SYSTEM, .msgtype = ABOX_SET_MODE };

		m.p[0] = a->audio_mode;
		ret = a5_ipc(a, &m);
		err = err ?: ret;
	}
	if (a->sound_type) {
		struct a5_msg m = { .ipcid = IPC_SYSTEM, .msgtype = ABOX_SET_TYPE };

		m.p[0] = a->sound_type;
		ret = a5_ipc(a, &m);
		err = err ?: ret;
	}
	if (a->vol_factor3_set) {
		ret = exynos9810_abox_svc_sfr_update(a->abox, ABOX_RDMA_VOL_FACTOR3,
						     GENMASK(23, 0), a->vol_factor3);
		err = err ?: ret;
	}
	a->replaying = false;
	if (err)
		goto fail;
	/* firmware controls bound so far, then ready (both under ctl_mutex) */
	mutex_lock(&a->ctl_mutex);
	err = a5_fw_pre_replay(a);
	if (!err) {
		WRITE_ONCE(a->sync_err, 0);
		WRITE_ONCE(a->svc_up, true);
	}
	mutex_unlock(&a->ctl_mutex);
	if (err)
		goto fail;
	mutex_unlock(&a->lock);
	wake_up_all(&a->ready_wq);	/* int10 r2: waiting opens go on */
	if (crownlte_loglimit(&a5_start_ll))
		dev_info(a->dev, A5 "ABOX service running: register cache synced, config replayed (attempt %u), PCM opens allowed\n",
			 try);
	else
		dev_dbg(a->dev, A5 "ABOX service running: register cache synced, config replayed (attempt %u), PCM opens allowed\n",
			try);
	return;

fail:
	/* opens stay refused; the next attempt syncs and replays everything again */
	a->replaying = false;
	regcache_cache_only(a->regmap, true);
	WRITE_ONCE(a->sync_err, err);
	retry = !READ_ONCE(a->dead);
	mutex_unlock(&a->lock);
	if (retry) {
		/* a failure: never limited; the backoff paces it (at most 12 an hour) */
		dev_err(a->dev, A5 "ABOX register sync / config replay failed (%d), attempt %u: retried in %lu ms, PCM opens refused until then\n",
			err, try, a5_start_backoff_ms(try));
		schedule_delayed_work(&a->start_work, msecs_to_jiffies(a5_start_backoff_ms(try)));
	} else {
		dev_err(a->dev, A5 "ABOX register sync / config replay failed (%d), attempt %u: the ABOX service failed, PCM opens refused\n",
			err, try);
	}
}

/* for the A5 self-test: 1 once the cache is synced, else -errno or 0 (pending) */
int crownlte_abox_a5_svc_up(void)
{
	struct a5 *a = READ_ONCE(a5_global);

	if (!a)
		return -ENODEV;
	return READ_ONCE(a->svc_up) ? 1 : READ_ONCE(a->sync_err);	/* <0 failed, 0 pending */
}
EXPORT_SYMBOL_GPL(crownlte_abox_a5_svc_up);

/*
 * ---- readiness for streams (int10 r2, Sol R2-S1) --------------------------
 * After a system resume the card is back in D0 through the ASoC resume
 * work, independent of the ABOX: the service boots again on the freezable
 * workqueue and start_work then syncs and replays (svc_up). An open in
 * between used to get -ENODEV, which ALSA's open loop does not retry. Now
 * the open waits for svc_up (woken by start_work), interruptibly and at
 * most A5_READY_WAIT_MS (the 30 s bound of the resume boot plus the sync
 * and replay); it fails at once, or wakes and fails, when the ABOX cannot
 * become usable: the service OFF or FAILED (a5_svc_failed() wakes) or the
 * card quarantine (crownlte_abox_a5_quarantine() wakes). A timeout fails
 * with -ETIMEDOUT (never -EAGAIN for a blocking open: ALSA's open loop
 * would then sleep on the PCM's open_wait without a bound).
 *
 * The same rule holds at the first boot, before the first service start:
 * the card registers at ~21 s, the service runs at ~40 s, and audioserver
 * opens the primary output in between. Waiting turns that into a delay
 * instead of a failed first open (dropped boot/notification sound, an
 * output marked broken until the next use); the bound keeps audioserver's
 * start from hanging if the A2 bring-up is slow (firmware load up to 60 s)
 * or fails.
 *
 * O_NONBLOCK (the FE substream's f_flags, set by snd_pcm_attach_substream()
 * before the open ops; a BE startup looks at its FE clients) does not
 * wait: -EAGAIN, which ALSA's open loop turns into -EBUSY for a
 * non-blocking open, its "would block".
 */
#define A5_READY_WAIT_MS	40000

static int a5_ready_state(struct a5 *a)
{
	enum abox_svc_state st;

	if (READ_ONCE(a->dead) || READ_ONCE(a->quarantined))
		return -ENODEV;
	st = exynos9810_abox_svc_state(a->abox, NULL);
	if (st == ABOX_SVC_OFF || st == ABOX_SVC_FAILED)
		return -ENODEV;
	return READ_ONCE(a->svc_up) && st == ABOX_SVC_RUNNING ? 1 : 0;
}

/* 0: usable now; -errno: refused (see above). @deadline: jiffies, 0 = start one */
static int a5_wait_ready(struct a5 *a, bool nonblock, unsigned long *deadline)
{
	long left;
	int r;

	if (!*deadline)
		*deadline = jiffies + msecs_to_jiffies(A5_READY_WAIT_MS);
	r = a5_ready_state(a);
	if (r)
		return r < 0 ? r : 0;
	if (nonblock)
		return -EAGAIN;
	if (time_after_eq(jiffies, *deadline))
		left = 0;
	else
		left = wait_event_interruptible_timeout(a->ready_wq, a5_ready_state(a) != 0,
							*deadline - jiffies);
	if (left < 0)
		return left;	/* -ERESTARTSYS: a signal or the freezer; the open restarts */
	r = a5_ready_state(a);
	if (r > 0)
		return 0;
	if (r < 0)
		return r;
	/* a failure: never limited */
	dev_err(a->dev, A5 "open: ABOX not usable within %u ms (service %s, start %d): -ETIMEDOUT\n",
		A5_READY_WAIT_MS,
		exynos9810_abox_svc_state(a->abox, NULL) == ABOX_SVC_RUNNING ? "running" : "not running",
		READ_ONCE(a->sync_err));
	return -ETIMEDOUT;
}

/* O_NONBLOCK of @ss, or for a BE of the FE that opens it (dpcm lock held by the caller) */
static bool a5_nonblock(struct snd_pcm_substream *ss)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(ss);
	struct snd_soc_dpcm *dpcm;
	int stream = ss->stream;

	if (!rtd->dai_link->no_pcm)
		return ss->f_flags & O_NONBLOCK;
	for_each_dpcm_fe(rtd, stream, dpcm) {
		struct snd_pcm_substream *fe = snd_soc_dpcm_get_substream(dpcm->fe, stream);

		if (fe && (fe->f_flags & O_NONBLOCK))
			return true;
	}
	return false;
}

void crownlte_abox_a5_quarantine(void)
{
	struct a5 *a = READ_ONCE(a5_global);

	if (!a)
		return;
	WRITE_ONCE(a->quarantined, true);
	wake_up_all(&a->ready_wq);
}
EXPORT_SYMBOL_GPL(crownlte_abox_a5_quarantine);

/* the A2 client's readiness (int10 r2, Sol R2-S2: the PM trial waits for it) */
static int a5_svc_ready(struct abox_svc_client *client)
{
	struct a5 *a = container_of(client, struct a5, client);

	if (READ_ONCE(a->dead) || READ_ONCE(a->quarantined))
		return -ESHUTDOWN;
	if (READ_ONCE(a->svc_up))
		return 1;
	return READ_ONCE(a->sync_err);	/* 0 pending, <0 the last start attempt failed (retried) */
}

/*
 * Every open stream ends DISCONNECTED (the service does not come back in
 * this boot), as snd_pcm_dev_disconnect() does: a running stream through
 * snd_pcm_stop() (its trigger then skips the IPC), any other by state;
 * poll/read/write/drain waiters are woken. No ABOX access: every svc call
 * refuses after the failure.
 */
static void a5_stop_dma(struct a5_dma *d)
{
	struct snd_pcm_substream *ss;

	mutex_lock(&d->sub_mutex);
	WRITE_ONCE(d->running, false);
	ss = d->substream;
	if (ss) {
		snd_pcm_stream_lock_irq(ss);
		if (ss->runtime) {
			if (snd_pcm_running(ss))
				snd_pcm_stop(ss, SNDRV_PCM_STATE_DISCONNECTED);
			__snd_pcm_set_state(ss->runtime, SNDRV_PCM_STATE_DISCONNECTED);
			wake_up(&ss->runtime->sleep);
			wake_up(&ss->runtime->tsleep);
		}
		snd_pcm_stream_unlock_irq(ss);
		dev_err(d->a->dev, A5 "%cDMA%d: ABOX service failed, stream disconnected\n",
			d->capture ? 'W' : 'R', d->id);
	}
	mutex_unlock(&d->sub_mutex);
}

static void a5_dead_work(struct work_struct *w)
{
	struct a5 *a = container_of(w, struct a5, dead_work);
	int i;

	for (i = 0; i < A5_NUM_RDMA; i++)
		a5_stop_dma(&a->rdma[i]);
	for (i = 0; i < A5_NUM_WDMA; i++)
		a5_stop_dma(&a->wdma[i]);
}

/* ---- PCM (4.9 abox_rdma.c / abox_wdma.c through IPC) ------------------- */

static const struct snd_pcm_hardware a5_pcm_hw = {
	.info = SNDRV_PCM_INFO_INTERLEAVED | SNDRV_PCM_INFO_BLOCK_TRANSFER |
		SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_MMAP_VALID,
	.formats = ABOX_SAMPLE_FORMATS,
	.channels_min = 1,
	.channels_max = 8,
	.buffer_bytes_max = BUFFER_BYTES_MAX,
	.period_bytes_min = PERIOD_BYTES_MIN,
	.period_bytes_max = PERIOD_BYTES_MAX,
	.periods_min = BUFFER_BYTES_MAX / PERIOD_BYTES_MAX,
	.periods_max = BUFFER_BYTES_MAX / PERIOD_BYTES_MIN,
};

/* the DMA behind an FE substream, or NULL (BE links, placeholders) */
static struct a5_dma *a5_dma_of(struct a5 *a, struct snd_pcm_substream *ss)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(ss);
	int id;

	if (rtd->dai_link->no_pcm)
		return NULL;
	id = snd_soc_rtd_to_cpu(rtd, 0)->id;
	if (id >= A5_RDMA0 && id < A5_RDMA0 + A5_NUM_RDMA)
		return &a->rdma[id - A5_RDMA0];
	if (id >= A5_WDMA0 && id < A5_WDMA0 + A5_NUM_WDMA)
		return &a->wdma[id - A5_WDMA0];
	return NULL;
}

static bool a5_is_placeholder(struct snd_pcm_substream *ss)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(ss);
	int id = snd_soc_rtd_to_cpu(rtd, 0)->id;

	return !rtd->dai_link->no_pcm && id >= A5_VTS_TRI && id <= A5_DP;
}

static int a5_pcm_msg(struct a5_dma *d, u32 type, s32 p1, s32 p2, s32 p3)
{
	struct a5_msg m = {
		.ipcid = d->capture ? IPC_PCMCAPTURE : IPC_PCMPLAYBACK,
		.task_id = d->id,
		.msgtype = type,
	};

	m.p[0] = d->id;
	m.p[1] = p1;
	m.p[2] = p2;
	m.p[3] = p3;
	return a5_ipc(d->a, &m);
}

static int a5_pcm_open(struct snd_soc_component *c, struct snd_pcm_substream *ss)
{
	struct a5 *a = snd_soc_component_get_drvdata(c);
	struct a5_dma *d = a5_dma_of(a, ss);
	unsigned long deadline = 0;
	int ret;

	if (a5_is_placeholder(ss)) {
		dev_info_ratelimited(a->dev, A5 "%s: VTS/DP not ported, refused\n",
				     snd_soc_substream_to_rtd(ss)->dai_link->name);
		return -ENODEV;
	}
	if (!d)
		return 0;
	if (d->type == DMA_CALL) {
		dev_info_ratelimited(a->dev, A5 "%cDMA%d (call, VSS/modem) not ported, refused\n",
				     d->capture ? 'W' : 'R', d->id);
		return -ENODEV;
	}
	if (!d->mapped)
		return -ENOMEM;
again:
	/* int10 r2: wait (bounded) until the ABOX is usable, see a5_wait_ready() */
	ret = a5_wait_ready(a, a5_nonblock(ss), &deadline);
	if (ret)
		return ret;
	ret = snd_soc_set_runtime_hwparams(ss, &a5_pcm_hw);
	if (ret)
		return ret;
	mutex_lock(&d->sub_mutex);
	/*
	 * int10 r1: re-checked with the substream set, under sub_mutex: a
	 * system suspend clears svc_up first and then looks at the substream
	 * under the same mutex (a5_svc_suspend()), so either it sees this
	 * open (and refuses the suspend) or this open sees svc_up cleared.
	 */
	if (!READ_ONCE(a->svc_up)) {
		mutex_unlock(&d->sub_mutex);
		goto again;	/* a suspend got in between: wait again, same deadline */
	}
	d->substream = ss;
	d->running = false;
	d->ack_enabled = false;
	mutex_unlock(&d->sub_mutex);
	ret = a5_pcm_msg(d, PCM_PLTDAI_OPEN, 0, 0, 0);
	if (ret) {
		mutex_lock(&d->sub_mutex);
		d->substream = NULL;
		mutex_unlock(&d->sub_mutex);
	}
	return ret;
}

static int a5_pcm_close(struct snd_soc_component *c, struct snd_pcm_substream *ss)
{
	struct a5 *a = snd_soc_component_get_drvdata(c);
	struct a5_dma *d = a5_dma_of(a, ss);
	int ret;

	if (!d || d->substream != ss)
		return 0;
	WRITE_ONCE(d->running, false);
	ret = a5_pcm_msg(d, PCM_PLTDAI_CLOSE, 0, 0, 0);
	mutex_lock(&d->sub_mutex);
	d->substream = NULL;
	mutex_unlock(&d->sub_mutex);
	cancel_work_sync(&d->period_work);
	return ret;
}

/* integration-10 (int8 loglimit rule): per-stream setup lines, the first 64 at info */
static struct crownlte_loglimit a5_stream_ll =
	CROWNLTE_LOGLIMIT_INIT("ABOX A5 stream setup lines", 64);

static int a5_pcm_hw_params(struct snd_soc_component *c, struct snd_pcm_substream *ss,
			    struct snd_pcm_hw_params *params)
{
	struct a5 *a = snd_soc_component_get_drvdata(c);
	struct a5_dma *d = a5_dma_of(a, ss);
	int ret;

	if (!d)
		return 0;
	if (params_buffer_bytes(params) > d->buf.bytes)
		return -EINVAL;
	snd_pcm_set_runtime_buffer(ss, &d->buf);
	ss->runtime->dma_bytes = params_buffer_bytes(params);
	ret = a5_pcm_msg(d, PCM_SET_BUFFER, d->iova, params_period_bytes(params),
			 params_periods(params));
	if (!ret)
		ret = a5_pcm_msg(d, PCM_PLTDAI_HW_PARAMS, params_rate(params),
				 params_width(params), params_channels(params));
	if (crownlte_loglimit(&a5_stream_ll) || ret)
		dev_info(a->dev, A5 "%cDMA%d: total %zu period %u (%u B) x %u, %u Hz, %d bit, %u ch: %d\n",
		 d->capture ? 'W' : 'R', d->id, ss->runtime->dma_bytes,
		 params_period_size(params), params_period_bytes(params), params_periods(params),
		 params_rate(params), params_width(params), params_channels(params), ret);
	return ret;
}

/* 4.9 abox_rdma_disable_barrier(): wait for the firmware to stop the DMA */
static void a5_dma_barrier(struct a5_dma *d)
{
	u32 reg = d->capture ? ABOX_WDMA_CTRL(d->id) : ABOX_RDMA_CTRL0(d->id);
	unsigned int us;

	for (us = 0; us < ABOX_DMA_TIMEOUT_US; us += 100) {
		if (!(a5_sfr(d->a, reg) & ABOX_DMA_ENABLE))
			return;
		usleep_range(100, 150);
	}
	dev_warn_ratelimited(d->a->dev, A5 "%cDMA%d disable timeout\n",
			     d->capture ? 'W' : 'R', d->id);
}

static int a5_pcm_hw_free(struct snd_soc_component *c, struct snd_pcm_substream *ss)
{
	struct a5 *a = snd_soc_component_get_drvdata(c);
	struct a5_dma *d = a5_dma_of(a, ss);

	if (!d)
		return 0;
	a5_pcm_msg(d, PCM_PLTDAI_HW_FREE, 0, 0, 0);
	a5_dma_barrier(d);
	if (!d->capture)
		usleep_range(600, 1200);	/* 4.9: let the UAIF FIFO drain */
	snd_pcm_set_runtime_buffer(ss, NULL);
	return 0;
}

static int a5_pcm_prepare(struct snd_soc_component *c, struct snd_pcm_substream *ss)
{
	struct a5 *a = snd_soc_component_get_drvdata(c);
	struct a5_dma *d = a5_dma_of(a, ss);

	if (!d)
		return 0;
	WRITE_ONCE(d->pointer, d->iova);
	if (!d->capture && (d->type == DMA_NORMAL || d->type == DMA_SYNC))
		memset(d->buf.area, 0, d->buf.bytes);	/* 4.9: no stale samples */
	return a5_pcm_msg(d, PCM_PLTDAI_PREPARE, 0, 0, 0);
}

static bool a5_trigger_starts(int cmd)
{
	return cmd == SNDRV_PCM_TRIGGER_START || cmd == SNDRV_PCM_TRIGGER_RESUME ||
	       cmd == SNDRV_PCM_TRIGGER_PAUSE_RELEASE;
}

static int a5_pcm_trigger(struct snd_soc_component *c, struct snd_pcm_substream *ss, int cmd)
{
	struct a5 *a = snd_soc_component_get_drvdata(c);
	struct a5_dma *d = a5_dma_of(a, ss);
	struct a5_msg m = { .ipcid = IPC_ERAP, .msgtype = REALTIME_STOP };
	int ret;

	if (!d)
		return 0;
	if (READ_ONCE(a->dead)) {	/* no ABOX access after the service failed */
		WRITE_ONCE(d->running, false);
		return a5_trigger_starts(cmd) ? -ENODEV : 0;
	}
	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
	case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
		WRITE_ONCE(d->running, true);
		ret = a5_pcm_msg(d, PCM_PLTDAI_TRIGGER, 1, 0, 0);
		if (ret)
			WRITE_ONCE(d->running, false);
		return ret;
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
	case SNDRV_PCM_TRIGGER_PAUSE_PUSH:
		WRITE_ONCE(d->running, false);
		ret = a5_pcm_msg(d, PCM_PLTDAI_TRIGGER, 0, 0, 0);
		if (!d->capture && d->type == DMA_REALTIME)
			ret = a5_ipc(a, &m);
		return ret;
	default:
		return -EINVAL;
	}
}

static snd_pcm_uframes_t a5_pcm_pointer(struct snd_soc_component *c,
					struct snd_pcm_substream *ss)
{
	struct a5 *a = snd_soc_component_get_drvdata(c);
	struct a5_dma *d = a5_dma_of(a, ss);
	struct snd_pcm_runtime *rt = ss->runtime;
	u32 p;
	size_t bytes;

	if (!d)
		return 0;
	p = READ_ONCE(d->pointer);
	bytes = snd_pcm_lib_buffer_bytes(ss);
	if (p < d->iova || p - d->iova > bytes || !bytes) {
		if (atomic_inc_return(&d->bad_pointer) <= 3)
			dev_warn(a->dev, A5 "%cDMA%d: firmware pointer %#x outside %#lx+%zu\n",
				 d->capture ? 'W' : 'R', d->id, p, d->iova, bytes);
		return 0;
	}
	return bytes_to_frames(rt, (p - d->iova) % bytes);
}

/* 4.9 abox_rdma_ack(): the firmware asked for the application pointer */
static int a5_pcm_ack(struct snd_soc_component *c, struct snd_pcm_substream *ss)
{
	struct a5 *a = snd_soc_component_get_drvdata(c);
	struct a5_dma *d = a5_dma_of(a, ss);
	struct snd_pcm_runtime *rt = ss->runtime;

	if (!d || !READ_ONCE(d->ack_enabled))
		return 0;
	return a5_pcm_msg(d, PCM_PLTDAI_ACK,
			  frames_to_bytes(rt, rt->control->appl_ptr % rt->buffer_size), 0, 0);
}

/* RDMA5: the 4.9 offload device exists (numbering), offload is not ported */
static int a5_compr_open(struct snd_soc_component *c, struct snd_compr_stream *cs)
{
	/* the card's audio block first, so it is logged and counted (Sol R4 A5 S1) */
	int ret = crownlte_a5_card_blocked(cs->private_data, "compressed open");

	if (ret)
		return ret;
	dev_info_ratelimited(c->dev, A5 "compressed offload (RDMA5) not ported, refused\n");
	return -ENODEV;
}

static const struct snd_compress_ops a5_compr_ops = {
	.open = a5_compr_open,
};

/* ---- SIFS DAIs (4.9 abox_sifs_hw_params/hw_free) ----------------------- */

static unsigned int a5_sifs_cnt_val(unsigned long aclk, unsigned int rate,
				    unsigned int physical_width, unsigned int channels)
{
	unsigned int n = 2 * (32 / physical_width), d = channels;

	return ((aclk * n) / d / rate) - 5 - 2;
}

/*
 * integration-10: the clock (CMU_AUD) and AUD pinctrl accesses below are
 * inside pd-aud and touched directly, not through the A2 service calls
 * (those are bounded in A2). Under the no-deadline A2 gate each section is
 * bounded (exynos9810-abox-a2.h; a no-op with the trial deadline). The
 * bound mutex is always taken innermost.
 */
#define A5_BOUND_MS	2000

static void a5_pd_begin(struct a5 *a, const char *what)
{
	mutex_lock(&a->bound_mutex);
	exynos9810_abox_a2_bound_begin(&a->bound, what, A5_BOUND_MS);
}

static void a5_pd_end(struct a5 *a)
{
	exynos9810_abox_a2_bound_end(&a->bound);
	mutex_unlock(&a->bound_mutex);
}

static int a5_sifs_hw_params(struct snd_pcm_substream *ss, struct snd_pcm_hw_params *params,
			     struct snd_soc_dai *dai)
{
	struct a5 *a = snd_soc_dai_get_drvdata(dai);
	struct snd_soc_pcm_runtime *be = snd_soc_substream_to_rtd(ss);
	struct snd_soc_dpcm *dpcm;
	int n = dai->id - A5_SIFS0;
	unsigned long aclk;
	unsigned int cnt;
	bool skip = true;

	if (ss->stream != SNDRV_PCM_STREAM_CAPTURE)
		return 0;
	/* the sifs count only matters when SIFS feeds an NSRC (not WDMA0) */
	for_each_dpcm_fe(be, ss->stream, dpcm)
		if (snd_soc_rtd_to_cpu(dpcm->fe, 0)->id != A5_WDMA0)
			skip = false;
	if (skip)
		return 0;
	a5_pd_begin(a, "A5 SIFS: bus clock rate");
	aclk = clk_get_rate(a->clk_bus);
	a5_pd_end(a);
	cnt = a5_sifs_cnt_val(aclk, params_rate(params), params_physical_width(params),
			      params_channels(params));
	if (crownlte_loglimit(&a5_stream_ll))
		dev_info(a->dev, A5 "SIFS%d capture count %u (%u bit, %u ch, %u Hz at %lu Hz)\n", n,
			 cnt, params_width(params), params_channels(params), params_rate(params), aclk);
	else
		dev_dbg(a->dev, A5 "SIFS%d capture count %u\n", n, cnt);
	switch (n) {
	case 0:
		return regmap_update_bits(a->regmap, ABOX_SPUS_CTRL_SIFS_CNT0, SIFS0_CNT_VAL,
					  FIELD_PREP(SIFS0_CNT_VAL, cnt));
	case 1:
		return regmap_update_bits(a->regmap, ABOX_SPUS_CTRL_SIFS_CNT0, SIFS1_CNT_VAL,
					  FIELD_PREP(SIFS1_CNT_VAL, cnt));
	default:
		return regmap_update_bits(a->regmap, ABOX_SPUS_CTRL_SIFS_CNT1, SIFS2_CNT_VAL,
					  FIELD_PREP(SIFS2_CNT_VAL, cnt));
	}
}

static int a5_sifs_hw_free(struct snd_pcm_substream *ss, struct snd_soc_dai *dai)
{
	struct a5 *a = snd_soc_dai_get_drvdata(dai);
	int n = dai->id - A5_SIFS0;

	if (ss->stream != SNDRV_PCM_STREAM_CAPTURE)
		return 0;
	switch (n) {
	case 0:
		return regmap_update_bits(a->regmap, ABOX_SPUS_CTRL_SIFS_CNT0, SIFS0_CNT_VAL, 0);
	case 1:
		return regmap_update_bits(a->regmap, ABOX_SPUS_CTRL_SIFS_CNT0, SIFS1_CNT_VAL, 0);
	default:
		return regmap_update_bits(a->regmap, ABOX_SPUS_CTRL_SIFS_CNT1, SIFS2_CNT_VAL, 0);
	}
}

static const struct snd_soc_dai_ops a5_sifs_ops = {
	.hw_params = a5_sifs_hw_params,
	.hw_free = a5_sifs_hw_free,
};

/* ---- UAIF DAIs (4.9 abox_if.c) ---------------------------------------- */

/* the SIF that this UAIF plays from / records into (4.9 found it via DAPM) */
static int a5_uaif_sif(struct a5 *a, int n, int stream, unsigned int *rate_msg,
		       unsigned int *fmt_msg)
{
	u32 v;
	int k;

	if (stream == SNDRV_PCM_STREAM_PLAYBACK) {
		v = (a5_sfr(a, ABOX_ROUTE_CTRL0) & ROUTE_UAIF_SPK(n)) >> ROUTE_UAIF_SPK_L(n);
		if (v < 1 || v > 3)
			return -ENOENT;	/* RESERVED or SIFMS: no SIF config */
		*rate_msg = SET_MIXER_SAMPLE_RATE + v - 1;
		*fmt_msg = SET_MIXER_FORMAT + v - 1;
		return 0;
	}
	v = a5_sfr(a, ABOX_ROUTE_CTRL1);
	for (k = 0; k < 4; k++) {
		if (((v & ROUTE_NSRC(k)) >> ROUTE_NSRC_L(k)) == 8 + n) {
			*rate_msg = SET_INMUX0_SAMPLE_RATE + k;
			*fmt_msg = SET_INMUX0_FORMAT + k;
			return 0;
		}
	}
	return -ENOENT;
}

/* 4.9 abox_register_bclk_usage() for the 48 kHz family; a->lock held */
static int a5_bclk_usage(struct a5 *a, int n, unsigned int rate, unsigned int ch,
			 unsigned int width)
{
	unsigned long pll, audif, want = 0;
	int i, ret;

	if (!rate) {
		a->uaif[n].audif_rate = 0;
		return 0;
	}
	pll = clk_get_rate(a->clk_pll);
	if (rate % 8000 || pll + AUD_PLL_TOLERANCE_HZ < AUD_PLL_RATE_HZ_FOR_48000 ||
	    pll > AUD_PLL_RATE_HZ_FOR_48000 + AUD_PLL_TOLERANCE_HZ) {
		dev_err(a->dev, A5 "UAIF%d %u Hz needs PLL_AUD for its rate family (now %lu Hz): not ported (no PLL write in A5)\n",
			n, rate, pll);
		return -EINVAL;
	}
	/* uaif_max_div 512 > 32: LCM-based audif rate (4.9) */
	audif = 384000UL * 96 * 2;
	if (audif < (unsigned long)rate * width * ch)
		audif = (unsigned long)rate * width * ch;
	a->uaif[n].audif_rate = audif;
	for (i = 0; i < A5_NUM_UAIF; i++)
		want = max(want, a->uaif[i].audif_rate);
	if (clk_get_rate(a->clk_audif) != want) {
		ret = clk_set_rate(a->clk_audif, want);
		if (ret || crownlte_loglimit(&a5_stream_ll))
			dev_info(a->dev, A5 "AUDIF %lu -> %lu Hz (want %lu): %d\n", clk_get_rate(a->clk_audif),
				 clk_get_rate(a->clk_audif), want, ret);
		if (ret)
			return ret;
	}
	return 0;
}

static int a5_uaif_startup(struct snd_pcm_substream *ss, struct snd_soc_dai *dai)
{
	struct a5 *a = snd_soc_dai_get_drvdata(dai);
	int n = dai->id - A5_UAIF0;
	struct a5_uaif *f = &a->uaif[n];
	unsigned long deadline = 0;
	int ret = 0;

	if (n == 1) {
		crownlte_a5_speaker_route_dropped(a->dev, "UAIF1 (MAX98512 link) start");
		return -EPERM;
	}
again:
	/* int10 r2: wait (bounded) until the ABOX is usable, see a5_wait_ready() */
	ret = a5_wait_ready(a, a5_nonblock(ss), &deadline);
	if (ret)
		return ret;
	mutex_lock(&a->lock);
	/* int10 r1: a system suspend clears svc_up and counts the users under a->lock */
	if (!a->svc_up) {
		mutex_unlock(&a->lock);
		goto again;	/* a suspend got in between: wait again, same deadline */
	}
	if (!f->users) {
		if (!f->pins) {
			ret = -ENODEV;
			goto out;
		}
		a5_pd_begin(a, "A5 UAIF startup: bclk on, pins muxed");
		ret = clk_prepare_enable(f->bclk);
		if (ret) {
			a5_pd_end(a);
			goto out;
		}
		ret = clk_prepare_enable(f->bclk_gate);
		if (ret) {
			clk_disable_unprepare(f->bclk);
			a5_pd_end(a);
			goto out;
		}
		f->clk_on = true;
		ret = pinctrl_select_state(a->pinctrl, f->pins);
		if (ret) {
			clk_disable_unprepare(f->bclk_gate);
			clk_disable_unprepare(f->bclk);
			f->clk_on = false;
			a5_pd_end(a);
			goto out;
		}
		a5_pd_end(a);
		if (crownlte_loglimit(&a5_stream_ll))
			dev_info(a->dev, A5 "UAIF%d pins muxed (I2S), bclk on\n", n);
		else
			dev_dbg(a->dev, A5 "UAIF%d pins muxed (I2S), bclk on\n", n);
	}
	f->users++;
out:
	mutex_unlock(&a->lock);
	if (!ret && ss->stream == SNDRV_PCM_STREAM_CAPTURE)
		ret = regmap_update_bits(a->regmap, ABOX_UAIF_CTRL0(n),
					 UAIF_DATA_MODE | UAIF_IRQ_MODE, UAIF_DATA_MODE);
	return ret;
}

static void a5_uaif_shutdown(struct snd_pcm_substream *ss, struct snd_soc_dai *dai)
{
	struct a5 *a = snd_soc_dai_get_drvdata(dai);
	int n = dai->id - A5_UAIF0;
	struct a5_uaif *f = &a->uaif[n];

	if (n == 1)
		return;
	/* 4.9: dpcm does not trigger STOP on a paused stream */
	if (ss->stream == SNDRV_PCM_STREAM_PLAYBACK)
		regmap_update_bits(a->regmap, ABOX_UAIF_CTRL0(n), UAIF_SPK_ENABLE, 0);
	mutex_lock(&a->lock);
	if (f->users && !--f->users && f->clk_on) {
		a5_pd_begin(a, "A5 UAIF shutdown: pins idle, bclk off");
		if (f->idle)
			pinctrl_select_state(a->pinctrl, f->idle);
		clk_disable_unprepare(f->bclk_gate);
		clk_disable_unprepare(f->bclk);
		a5_pd_end(a);
		f->clk_on = false;
		if (crownlte_loglimit(&a5_stream_ll))
			dev_info(a->dev, A5 "UAIF%d pins idle, bclk off\n", n);
		else
			dev_dbg(a->dev, A5 "UAIF%d pins idle, bclk off\n", n);
	}
	mutex_unlock(&a->lock);
}

static int a5_uaif_set_fmt(struct snd_soc_dai *dai, unsigned int fmt)
{
	struct a5 *a = snd_soc_dai_get_drvdata(dai);
	int n = dai->id - A5_UAIF0;
	u32 c0 = 0, c1 = 0;

	switch (fmt & SND_SOC_DAIFMT_FORMAT_MASK) {
	case SND_SOC_DAIFMT_I2S:
		break;
	case SND_SOC_DAIFMT_DSP_A:
		c1 |= UAIF_WS_MODE;
		break;
	default:
		return -EINVAL;
	}
	switch (fmt & SND_SOC_DAIFMT_INV_MASK) {
	case SND_SOC_DAIFMT_NB_NF:
		c1 |= UAIF_BCLK_POLARITY;
		break;
	case SND_SOC_DAIFMT_NB_IF:
		c1 |= UAIF_BCLK_POLARITY | UAIF_WS_POLAR;
		break;
	case SND_SOC_DAIFMT_IB_NF:
		break;
	case SND_SOC_DAIFMT_IB_IF:
		c1 |= UAIF_WS_POLAR;
		break;
	default:
		return -EINVAL;
	}
	/*
	 * 6.12 hands a CPU DAI the link format flipped to its own side
	 * (snd_soc_runtime_set_dai_fmt()): BP_FP = this UAIF provides BCLK/WS.
	 * The 4.9 link "CBS_CFS" (codec slave) arrives here as BP_FP.
	 */
	switch (fmt & SND_SOC_DAIFMT_CLOCK_PROVIDER_MASK) {
	case SND_SOC_DAIFMT_BP_FP:	/* ABOX is master (4.9 CBS_CFS) */
		c0 |= UAIF_MODE;
		break;
	case SND_SOC_DAIFMT_BC_FC:	/* the other side is master */
		break;
	default:
		return -EINVAL;
	}
	if (n == 1)
		return 0;	/* never touched: the amp link */
	regmap_update_bits(a->regmap, ABOX_UAIF_CTRL0(n), UAIF_MODE, c0);
	return regmap_update_bits(a->regmap, ABOX_UAIF_CTRL1(n),
				  UAIF_WS_MODE | UAIF_BCLK_POLARITY | UAIF_WS_POLAR, c1);
}

static int a5_uaif_hw_params(struct snd_pcm_substream *ss, struct snd_pcm_hw_params *params,
			     struct snd_soc_dai *dai)
{
	struct a5 *a = snd_soc_dai_get_drvdata(dai);
	int n = dai->id - A5_UAIF0;
	struct a5_uaif *f = &a->uaif[n];
	unsigned int rate = params_rate(params), ch = params_channels(params);
	unsigned int width = params_width(params), rate_msg, fmt_msg;
	u32 c1;
	int ret;

	switch (params_format(params)) {
	case SNDRV_PCM_FORMAT_S16:
	case SNDRV_PCM_FORMAT_S24:
	case SNDRV_PCM_FORMAT_S32:
		break;
	default:
		return -EINVAL;
	}
	if (ch != 1 && ch != 2 && ch != 4 && ch != 6 && ch != 8)
		return -EINVAL;
	mutex_lock(&a->lock);
	a5_pd_begin(a, "A5 UAIF hw_params: AUDIF/bclk rates");
	ret = a5_bclk_usage(a, n, rate, ch, width);
	if (!ret) {
		unsigned long bclk;

		ret = clk_set_rate(f->bclk, rate * ch * width);
		bclk = clk_get_rate(f->bclk);
		a5_pd_end(a);
		if (ret || crownlte_loglimit(&a5_stream_ll))
			dev_info(a->dev, A5 "UAIF%d %c: %u Hz %u bit %u ch, bclk %lu Hz: %d\n", n,
				 ss->stream == SNDRV_PCM_STREAM_CAPTURE ? 'C' : 'P', rate, width, ch,
				 bclk, ret);
	} else {
		a5_pd_end(a);
	}
	/* 4.9 abox_hw_params_fixup_helper(): the SIF follows the UAIF ("auto config") */
	if (!ret && !a5_uaif_sif(a, n, ss->stream, &rate_msg, &fmt_msg)) {
		a->sif_auto_config[a5_sif_idx(rate_msg)] = true;
		ret = a5_sif_rate_ipc(a, rate, rate_msg);
		if (!ret)
			ret = a5_sif_format_ipc(a, params_format(params), ch, fmt_msg);
	}
	mutex_unlock(&a->lock);
	if (ret)
		return ret;
	c1 = FIELD_PREP(UAIF_SBIT_MAX, width - 1) | FIELD_PREP(UAIF_SLOT_MAX, ch - 1) |
	     FIELD_PREP(UAIF_FORMAT, a5_hw_format(width, ch));
	if (ch != 2)
		c1 |= FIELD_PREP(UAIF_VALID_STR, width - 1) | FIELD_PREP(UAIF_VALID_END, width - 1);
	return regmap_update_bits(a->regmap, ABOX_UAIF_CTRL1(n),
				  UAIF_SBIT_MAX | UAIF_SLOT_MAX | UAIF_FORMAT | UAIF_VALID_STR |
				  UAIF_VALID_END, c1);
}

static int a5_uaif_hw_free(struct snd_pcm_substream *ss, struct snd_soc_dai *dai)
{
	struct a5 *a = snd_soc_dai_get_drvdata(dai);

	mutex_lock(&a->lock);
	a5_bclk_usage(a, dai->id - A5_UAIF0, 0, 0, 0);
	mutex_unlock(&a->lock);
	return 0;
}

static int a5_uaif_trigger(struct snd_pcm_substream *ss, int cmd, struct snd_soc_dai *dai)
{
	struct a5 *a = snd_soc_dai_get_drvdata(dai);
	int n = dai->id - A5_UAIF0;
	u32 bit = ss->stream == SNDRV_PCM_STREAM_CAPTURE ? UAIF_MIC_ENABLE : UAIF_SPK_ENABLE;

	if (READ_ONCE(a->dead))	/* no ABOX access after the service failed */
		return a5_trigger_starts(cmd) ? -ENODEV : 0;
	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
	case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
		return regmap_update_bits(a->regmap, ABOX_UAIF_CTRL0(n), bit, bit);
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
	case SNDRV_PCM_TRIGGER_PAUSE_PUSH:
		/* 4.9: playback keeps SPK_ENABLE until shutdown (FIFO flush) */
		if (ss->stream == SNDRV_PCM_STREAM_CAPTURE)
			return regmap_update_bits(a->regmap, ABOX_UAIF_CTRL0(n), bit, 0);
		return 0;
	default:
		return -EINVAL;
	}
}

static const struct snd_soc_dai_ops a5_uaif_ops = {
	.startup = a5_uaif_startup,
	.shutdown = a5_uaif_shutdown,
	.set_fmt = a5_uaif_set_fmt,
	.hw_params = a5_uaif_hw_params,
	.hw_free = a5_uaif_hw_free,
	.trigger = a5_uaif_trigger,
};

/* DSD output: no pins and no codec on crownlte */
static int a5_dsif_startup(struct snd_pcm_substream *ss, struct snd_soc_dai *dai)
{
	dev_info_ratelimited(dai->dev, A5 "DSIF (DSD) not ported, refused\n");
	return -EOPNOTSUPP;
}

static const struct snd_soc_dai_ops a5_dsif_ops = {
	.startup = a5_dsif_startup,
};

/* 4.9 set_tristate: Q-channel off = the bit clock runs before the codec FLL locks */
int crownlte_abox_a5_uaif_tristate(struct snd_soc_pcm_runtime *rtd, int tristate)
{
	struct snd_soc_dai *dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct a5 *a = snd_soc_dai_get_drvdata(dai);
	int n = dai->id - A5_UAIF0;

	if (n < 0 || n >= A5_NUM_UAIF || n == 1)
		return -EINVAL;
	return regmap_update_bits(a->regmap, ABOX_QCHANNEL_DISABLE, QCH_BCLK_UAIF(n),
				  tristate ? 0 : QCH_BCLK_UAIF(n));
}
EXPORT_SYMBOL_GPL(crownlte_abox_a5_uaif_tristate);

/*
 * BE fixup (4.9 abox_hw_params_fixup_helper() + abox_if_hw_params_fixup()):
 * a UAIF BE runs at its "UAIFn rate/width/channel" config; a SIFS BE at the
 * config of the UAIF that plays from it, else at its SIF's current config.
 */
static void a5_fix(struct snd_pcm_hw_params *params, unsigned int rate,
		   unsigned int ch, unsigned int width)
{
	struct snd_interval *r = hw_param_interval(params, SNDRV_PCM_HW_PARAM_RATE);
	struct snd_interval *c = hw_param_interval(params, SNDRV_PCM_HW_PARAM_CHANNELS);
	struct snd_mask *f = hw_param_mask(params, SNDRV_PCM_HW_PARAM_FORMAT);

	if (rate)
		*r = (struct snd_interval){ .min = rate, .max = rate, .integer = 1 };
	if (ch)
		*c = (struct snd_interval){ .min = ch, .max = ch, .integer = 1 };
	if (width) {
		snd_mask_none(f);
		snd_mask_set_format(f, a5_width_to_format(width));
	}
}

int crownlte_abox_a5_be_fixup(struct snd_soc_pcm_runtime *rtd,
			      struct snd_pcm_hw_params *params)
{
	struct snd_soc_dai *dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct a5 *a = snd_soc_dai_get_drvdata(dai);
	int id = dai->id, n, i;
	u32 route;

	if (!a)
		return -ENODEV;
	mutex_lock(&a->lock);
	if (id >= A5_UAIF0 && id < A5_UAIF0 + A5_NUM_UAIF) {
		struct a5_uaif *f = &a->uaif[id - A5_UAIF0];

		a5_fix(params, f->rate, f->channels, f->width);
	} else if (id >= A5_SIFS0 && id < A5_SIFS0 + A5_NUM_SIFS) {
		n = id - A5_SIFS0;
		route = a5_sfr(a, ABOX_ROUTE_CTRL0);
		for (i = 0; i < A5_NUM_UAIF; i++)
			if (((route & ROUTE_UAIF_SPK(i)) >> ROUTE_UAIF_SPK_L(i)) == n + 1)
				break;
		if (i < A5_NUM_UAIF)
			a5_fix(params, a->uaif[i].rate, a->uaif[i].channels, a->uaif[i].width);
		else
			a5_fix(params, a5_get_sif_rate(a, SET_MIXER_SAMPLE_RATE + n),
			       a5_get_sif_channels(a, SET_MIXER_FORMAT + n),
			       snd_pcm_format_width(a5_get_sif_format(a, SET_MIXER_FORMAT + n)));
	}
	mutex_unlock(&a->lock);
	return 0;
}
EXPORT_SYMBOL_GPL(crownlte_abox_a5_be_fixup);

/* ---- DAIs ------------------------------------------------------------- */

#define A5_STREAM(sname, chmin, chmax, fmts) { \
	.stream_name = sname, .channels_min = chmin, .channels_max = chmax, \
	.rates = SNDRV_PCM_RATE_KNOT, .rate_min = 8000, .rate_max = 384000, \
	.formats = fmts }

#define A5_RDMA(x, extra...) { \
	.name = "RDMA" #x, .id = A5_RDMA0 + x, \
	.playback = A5_STREAM("RDMA" #x " Playback", 1, 8, ABOX_SAMPLE_FORMATS), extra }
#define A5_WDMA(x) { \
	.name = "WDMA" #x, .id = A5_WDMA0 + x, \
	.capture = A5_STREAM("WDMA" #x " Capture", 1, 8, ABOX_SAMPLE_FORMATS) }
#define A5_SIFS(x) { \
	.name = "SIFS" #x, .id = A5_SIFS0 + x, \
	.playback = A5_STREAM("SIFS" #x " Playback", 1, 8, ABOX_SAMPLE_FORMATS), \
	.capture = A5_STREAM("SIFS" #x " Capture", 1, 8, ABOX_SAMPLE_FORMATS), \
	.ops = &a5_sifs_ops }
#define A5_UAIF(x) { \
	.name = "UAIF" #x, .id = A5_UAIF0 + x, \
	.playback = A5_STREAM("UAIF" #x " Playback", 1, 8, ABOX_SAMPLE_FORMATS), \
	.capture = A5_STREAM("UAIF" #x " Capture", 1, 8, ABOX_SAMPLE_FORMATS), \
	.ops = &a5_uaif_ops, .symmetric_rate = 1, .symmetric_channels = 1, \
	.symmetric_sample_bits = 1 }

/* RDMA5: the 4.9 compress (offload) device, so the numbering stays */
static const struct snd_soc_dai_ops a5_rdma5_ops = {
	.compress_new = snd_soc_new_compress,
};

static struct snd_soc_dai_driver a5_dais[A5_NUM_DAIS] = {
	A5_RDMA(0), A5_RDMA(1), A5_RDMA(2), A5_RDMA(3), A5_RDMA(4),
	A5_RDMA(5, .ops = &a5_rdma5_ops),
	A5_RDMA(6), A5_RDMA(7),
	A5_WDMA(0), A5_WDMA(1), A5_WDMA(2), A5_WDMA(3), A5_WDMA(4),
	A5_SIFS(0), A5_SIFS(1), A5_SIFS(2),
	A5_UAIF(0), A5_UAIF(1), A5_UAIF(2), A5_UAIF(3),
	{
		.name = "DSIF", .id = A5_DSIF,
		.playback = A5_STREAM("DSIF Playback", 2, 2, SNDRV_PCM_FMTBIT_S32),
		.ops = &a5_dsif_ops,
	},
	{
		.name = "vts-tri", .id = A5_VTS_TRI,
		.capture = A5_STREAM("VTS-Trigger Capture", 1, 2, SNDRV_PCM_FMTBIT_S16),
	},
	{
		.name = "vts-rec", .id = A5_VTS_REC,
		.capture = A5_STREAM("VTS-Record Capture", 1, 2, SNDRV_PCM_FMTBIT_S16),
	},
	{
		.name = "audio_cpu_dummy", .id = A5_DP,
		.playback = A5_STREAM("DP Audio Playback", 1, 8, ABOX_SAMPLE_FORMATS),
	},
};

/* ---- component -------------------------------------------------------- */

static int a5_cmpnt_probe(struct snd_soc_component *c)
{
	struct a5 *a = snd_soc_component_get_drvdata(c);
	struct a5_fw_comp *fc;
	unsigned int i;
	int ret;

	snd_soc_component_init_regmap(c, a->regmap);
	ret = snd_soc_add_component_controls(c, a5_if_controls, ARRAY_SIZE(a5_if_controls));
	if (ret)
		return ret;
	/*
	 * A5b R1: the firmware controls of a5_fw_pre[] exist from card
	 * registration on (placeholders). One that cannot be added gives way:
	 * the reported component is then added late, as before. No lock:
	 * comp_work touches the placeholders only once cmpnt is set below
	 * (and cmpnt_remove drained it), and controls are never added under
	 * comp_mutex (Sol R1 A5 S4).
	 */
	for (fc = a->pre; fc < a->pre + ARRAY_SIZE(a->pre); fc++) {
		if (fc->abandoned)
			continue;
		for (i = 0; i < fc->nctl; i++) {
			struct a5_fw_ctl *fctl = &fc->ctl[i];
			struct snd_kcontrol_new kc = {
				.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
				.access = SNDRV_CTL_ELEM_ACCESS_READWRITE,
				.info = a5_fw_ctl_info,
				.get = a5_fw_ctl_get,
				.put = a5_fw_ctl_put,
				.name = fctl->kname,
				.private_value = (unsigned long)fctl,
			};

			if (fctl->added)
				continue;
			ret = snd_soc_add_component_controls(c, &kc, 1);
			if (ret) {
				dev_err(a->dev, A5 "placeholder \"%s\" not added (%d): component \"%s\" added when reported\n",
					fctl->kname, ret, fc->name);
				fc->abandoned = true;
				a5_fw_pre_remove(c, fc);	/* the ones added so far */
				break;
			}
			fctl->added = true;
		}
	}
	mutex_lock(&a->comp_mutex);
	a->cmpnt = c;
	mutex_unlock(&a->comp_mutex);
	/* firmware components reported before the card bound */
	schedule_work(&a->comp_work);
	return 0;
}

static void a5_cmpnt_remove(struct snd_soc_component *c)
{
	struct a5 *a = snd_soc_component_get_drvdata(c);

	/*
	 * Clear first, then drain (Sol R2 A5 S2): a worker that captured the
	 * component finishes before this returns, any later one sees NULL.
	 */
	struct a5_fw_comp *fc;
	unsigned int i;

	mutex_lock(&a->comp_mutex);
	a->cmpnt = NULL;
	mutex_unlock(&a->comp_mutex);
	cancel_work_sync(&a->comp_work);
	/*
	 * The card's cleanup frees the kcontrols: forget what was added, so a
	 * re-probe of the card registers every firmware control again (Sol R3
	 * A5 S3). The allocated names (.kname) are kept and reused.
	 */
	mutex_lock(&a->comp_mutex);
	for (fc = a->comp; fc < a->comp + ARRAY_SIZE(a->comp); fc++) {
		fc->complete = false;
		for (i = 0; i < fc->nctl; i++)
			fc->ctl[i].added = false;
	}
	for (fc = a->pre; fc < a->pre + ARRAY_SIZE(a->pre); fc++)
		for (i = 0; i < fc->nctl; i++)
			fc->ctl[i].added = false;
	a->nctl_registered = 0;
	mutex_unlock(&a->comp_mutex);
}

static const struct snd_soc_component_driver a5_cmpnt = {
	.name = "crownlte-abox-a5",
	.probe = a5_cmpnt_probe,
	.remove = a5_cmpnt_remove,
	.controls = a5_controls,
	.num_controls = ARRAY_SIZE(a5_controls),
	.dapm_widgets = a5_widgets,
	.num_dapm_widgets = ARRAY_SIZE(a5_widgets),
	.dapm_routes = a5_routes,
	.num_dapm_routes = ARRAY_SIZE(a5_routes),
	.open = a5_pcm_open,
	.close = a5_pcm_close,
	.hw_params = a5_pcm_hw_params,
	.hw_free = a5_pcm_hw_free,
	.prepare = a5_pcm_prepare,
	.trigger = a5_pcm_trigger,
	.pointer = a5_pcm_pointer,
	.ack = a5_pcm_ack,
	.compress_ops = &a5_compr_ops,
};

/* ---- probe ------------------------------------------------------------ */

static void a5_dma_release(void *data)
{
	struct a5_dma *d = data;

	if (d->mapped)
		exynos9810_abox_svc_unmap(d->a->abox, d->iova, d->buf.bytes);
	d->mapped = false;
}

static int a5_dma_init(struct a5 *a, struct a5_dma *d, int id, bool capture)
{
	d->a = a;
	d->id = id;
	d->capture = capture;
	d->type = capture ? a5_wdma_type[id] : a5_rdma_type[id];
	d->iova = capture ? IOVA_WDMA_BUFFER(id) : IOVA_RDMA_BUFFER(id);
	mutex_init(&d->sub_mutex);
	INIT_WORK(&d->period_work, a5_period_work);
	if (d->type == DMA_CALL || d->type == DMA_COMPRESS)
		return 0;	/* refused at open: no buffer, no window */
	d->buf.dev.type = SNDRV_DMA_TYPE_DEV;
	d->buf.dev.dev = a->dev;
	d->buf.dev.dir = capture ? DMA_FROM_DEVICE : DMA_TO_DEVICE;
	d->buf.bytes = BUFFER_BYTES_MAX;
	d->buf.area = dmam_alloc_coherent(a->dev, d->buf.bytes, &d->buf.addr, GFP_KERNEL);
	if (!d->buf.area)
		return -ENOMEM;
	/*
	 * Mapped now, at probe, long before the A2 service boot: a firmware
	 * access to an unmapped PCM window would be backed by the A2 fault
	 * sink, and the window could then not be mapped any more.
	 */
	if (!exynos9810_abox_svc_map(a->abox, d->iova, d->buf.addr, d->buf.bytes))
		d->mapped = true;
	return devm_add_action_or_reset(a->dev, a5_dma_release, d);
}

static int a5_uaif_init(struct a5 *a, int n)
{
	struct a5_uaif *f = &a->uaif[n];
	char name[24];

	f->width = 16;
	f->channels = 2;
	f->rate = n == 3 ? 16000 : 48000;
	if (n == 1)
		return 0;	/* the amp link: no clock, no pins */
	snprintf(name, sizeof(name), "bclk%d", n);
	f->bclk = devm_clk_get(a->dev, name);
	if (IS_ERR(f->bclk))
		return dev_err_probe(a->dev, PTR_ERR(f->bclk), "%s\n", name);
	snprintf(name, sizeof(name), "bclk%d_gate", n);
	f->bclk_gate = devm_clk_get(a->dev, name);
	if (IS_ERR(f->bclk_gate))
		return dev_err_probe(a->dev, PTR_ERR(f->bclk_gate), "%s\n", name);
	snprintf(name, sizeof(name), "uaif%d", n);
	f->pins = pinctrl_lookup_state(a->pinctrl, name);
	snprintf(name, sizeof(name), "uaif%d-idle", n);
	f->idle = pinctrl_lookup_state(a->pinctrl, name);
	if (IS_ERR(f->pins) || IS_ERR(f->idle)) {
		dev_warn(a->dev, A5 "UAIF%d: no pin states, the UAIF cannot start\n", n);
		f->pins = NULL;
		f->idle = NULL;
	}
	return 0;
}

static void a5_put_dev(void *dev)
{
	put_device(dev);
}

/*
 * Detach from the A2 service (no rx/failed callback runs or will run after
 * it returns), then drain every work the callbacks or the component may
 * have queued, before devm frees the state they use (Sol R2 A5 S3).
 */
static void a5_quiesce(struct a5 *a)
{
	int i;

	exynos9810_abox_svc_detach(a->abox, &a->client);
	cancel_work_sync(&a->comp_work);
	cancel_work_sync(&a->dead_work);
	cancel_delayed_work_sync(&a->start_work);
	for (i = 0; i < A5_NUM_RDMA; i++)
		cancel_work_sync(&a->rdma[i].period_work);
	for (i = 0; i < A5_NUM_WDMA; i++)
		cancel_work_sync(&a->wdma[i].period_work);
}

static int a5_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np;
	struct platform_device *abox_pdev;
	struct a5 *a;
	int i, ret;

	np = of_parse_phandle(dev->of_node, "samsung,abox", 0);
	if (!np)
		return dev_err_probe(dev, -EINVAL, "samsung,abox\n");
	abox_pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!abox_pdev)
		return -EPROBE_DEFER;
	ret = devm_add_action_or_reset(dev, a5_put_dev, &abox_pdev->dev);
	if (ret)
		return ret;
	if (!abox_pdev->dev.driver)
		return -EPROBE_DEFER;	/* the A2 boot driver owns the domain */
	if (exynos9810_abox_svc_state(&abox_pdev->dev, NULL) == ABOX_SVC_OFF)
		return dev_err_probe(dev, -ENODEV, "ABOX node without samsung,abox-a2-service\n");

	a = devm_kzalloc(dev, sizeof(*a), GFP_KERNEL);
	if (!a)
		return -ENOMEM;
	a->dev = dev;
	a->abox = &abox_pdev->dev;
	mutex_init(&a->lock);
	mutex_init(&a->bound_mutex);
	mutex_init(&a->ctl_mutex);
	mutex_init(&a->comp_mutex);
	spin_lock_init(&a->comp_lock);
	INIT_WORK(&a->dead_work, a5_dead_work);
	INIT_DELAYED_WORK(&a->start_work, a5_start_work);
	ret = a5_fw_pre_init(a);
	if (ret)
		return ret;
	init_waitqueue_head(&a->ctl_wait);
	init_waitqueue_head(&a->ready_wq);
	INIT_WORK(&a->comp_work, a5_comp_work);
	platform_set_drvdata(pdev, a);
	for (i = 0; i < A5_NUM_SIF; i++) {
		a->sif_rate[i] = a->sif_rate_min[i] = 48000;
		a->sif_format[i] = a->sif_format_min[i] = SNDRV_PCM_FORMAT_S16;
		a->sif_channels[i] = a->sif_channels_min[i] = 2;
	}

	a->regmap = devm_regmap_init(dev, NULL, a, &a5_regmap_config);
	if (IS_ERR(a->regmap))
		return PTR_ERR(a->regmap);
	/* A5b: no ABOX access until start_work (service running) */
	regcache_cache_only(a->regmap, true);
	a->clk_audif = devm_clk_get(dev, "audif");
	a->clk_bus = devm_clk_get(dev, "bus");
	a->clk_pll = devm_clk_get(dev, "pll");
	if (IS_ERR(a->clk_audif) || IS_ERR(a->clk_bus) || IS_ERR(a->clk_pll))
		return dev_err_probe(dev, -EINVAL, "clocks audif/bus/pll\n");
	a->pinctrl = devm_pinctrl_get(dev);
	if (IS_ERR(a->pinctrl))
		return dev_err_probe(dev, PTR_ERR(a->pinctrl), "pinctrl\n");
	for (i = 0; i < A5_NUM_UAIF; i++) {
		ret = a5_uaif_init(a, i);
		if (ret)
			return ret;
	}

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;
	for (i = 0; i < A5_NUM_RDMA; i++) {
		ret = a5_dma_init(a, &a->rdma[i], i, false);
		if (ret)
			return ret;
	}
	for (i = 0; i < A5_NUM_WDMA; i++) {
		ret = a5_dma_init(a, &a->wdma[i], i, true);
		if (ret)
			return ret;
	}

	a->client.rx = a5_rx;
	a->client.failed = a5_svc_failed;
	a->client.started = a5_svc_started;
	a->client.suspend = a5_svc_suspend;
	a->client.ready = a5_svc_ready;
	ret = exynos9810_abox_svc_attach(a->abox, &a->client);
	if (ret)
		return dev_err_probe(dev, ret, "ABOX service attach\n");
	/* A5b: already running (attached after the start): sync now */
	if (exynos9810_abox_svc_state(a->abox, NULL) == ABOX_SVC_RUNNING)
		mod_delayed_work(system_wq, &a->start_work, 0);
	ret = devm_snd_soc_register_component(dev, &a5_cmpnt, a5_dais, ARRAY_SIZE(a5_dais));
	if (ret) {
		a5_quiesce(a);
		return ret;
	}
	WRITE_ONCE(a5_global, a);
	dev_info(dev, A5 "ABOX ASoC: %d DAIs, 13 PCM windows mapped at 0x91000000/0x92000000 (128 KiB each), firmware service %s\n",
		 A5_NUM_DAIS, exynos9810_abox_svc_state(a->abox, NULL) == ABOX_SVC_RUNNING ?
		 "running" : "pending");
	return 0;
}

static void a5_remove(struct platform_device *pdev)
{
	struct a5 *a = platform_get_drvdata(pdev);

	/*
	 * The component (devm) is unregistered after this returns; its remove
	 * clears cmpnt and drains comp_work again (a5_cmpnt_remove()).
	 */
	WRITE_ONCE(a5_global, NULL);
	a5_quiesce(a);
}

static const struct of_device_id a5_match[] = {
	{ .compatible = "samsung,exynos9810-abox-a5" },
	{ }
};
MODULE_DEVICE_TABLE(of, a5_match);

static struct platform_driver a5_driver = {
	.driver = {
		.name = "crownlte-abox-a5",
		.of_match_table = a5_match,
		.suppress_bind_attrs = true,
	},
	.probe = a5_probe,
	.remove = a5_remove,
};
module_platform_driver(a5_driver);

MODULE_DESCRIPTION("crownlte audio A5: ABOX ASoC (4.9 abox port on the A2 service)");
MODULE_LICENSE("GPL");
