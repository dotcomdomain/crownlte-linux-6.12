// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung sec_ts "Y771" touchscreen controller, stage 1 (read-mostly),
 * for the Galaxy Note9 (SM-N960F crownlte).
 *
 * Reference: the 4.9 vendor driver running on the phone,
 * drivers/input/touchscreen/sec_ts/y771/ (CONFIG_TOUCHSCREEN_SEC_TS_Y771),
 * DT crownlte_eur_open_26 hsi2c@104B0000/touchscreen@48.
 *
 * What this driver does NOT contain, by design:
 *  - no firmware update of any kind (4.9 sec_ts_fw.c, which can flash the IC
 *    from sec_ts_probe() -> sec_ts_firmware_update_on_probe()), no
 *    request_firmware(), no FLASH_ERASE/FLASH_WRITE/ENTER_FW_MODE opcodes;
 *  - no calibration, TCLM or NVM access (4.9 sec_ts_read_info_work(),
 *    SEC_TS_CMD_NVM, factory/raw-data tests), no sponge library writes;
 *  - no regulator framework use and no PMIC access other than the two
 *    touch rail registers below.
 *
 * Power (stage 2, DT samsung,acpm-touch-power, default off). SBoot leaves
 * the IC unpowered: S2MPS18 L35CTRL 0x6c = 0x2c and L43CTRL 0x74 = 0x30
 * (vsel 1.8 V / 3.0 V, enable bits 7:6 clear). With the property set, and
 * the S2MPS18 node's samsung,touch-rail-update policy, probe does what 4.9
 * sec_ts_power() + s2m_enable() did through ACPM:
 *   read 0x6c/0x74; require vsel 0x2c/0x30 and modes 00 or the 4.9 mode;
 *   LDO35 tsp_io: update 0x6c val 0x80 mask 0xc0, read back 0xac; 1-2 ms;
 *   LDO43 tsp_avdd (only if 0x6c reads 0xac): update 0x74 val 0xc0 mask
 *   0xc0, read back 0xf0; 70 ms (4.9 sec_ts_start_device()); then wait for
 *   the IC's boot-complete event as 4.9 sec_ts_wait_for_ready().
 * Off (only on a probe failure and at shutdown): LDO43 val 0x00, 4 ms,
 * LDO35 val 0x00. At most two power-on sequences per boot. The ACPM
 * transport (acpm_mfd.c) enforces the same values, order and limit.
 *
 * Every I2C transaction goes through sec_ts_read()/sec_ts_write(), which
 * refuse any opcode outside two fixed allowlists. The opcodes ever written
 * are the runtime commands 4.9 sends in its normal path, all volatile (the
 * IC does not retain them; 4.9 sec_ts_reinit() re-sends them):
 *  - SET_TOUCHFUNCTION (0x30, 2 bytes) and SENSE_ON (0x10) at start and
 *    after an IC watchdog reset (4.9 sec_ts_start_device(),
 *    sec_ts_read_event());
 *  - hw2 (only with the DT opt-in samsung,hw2-touch-cmd; without it none of
 *    the following exists and an IC reset re-sends SENSE_ON + the touch
 *    functions exactly as before), the 4.9 sec_cmd mode commands
 *    (/sys/class/sec/tsp/cmd) and their re-send after an IC reset: SET_TOUCHFUNCTION glove (bit 3) and cover
 *    (bit 2) bits, SET_COVERTYPE (0x38), SET_CHARGER_MODE (0x32),
 *    EDGE_DEADZONE (0xE5, re-sent once requested, also 0), SET_TOUCHABLE_AREA
 *    (0xED), SET_BRUSH_MODE (0xEF), 1 byte each;
 *  - hw2, the S Pen hook (4.9 set_spen_mode(), include/linux/
 *    crownlte_touch_pen.h): SET_SPENMODE (0xF3, 1 byte: 0 global scan,
 *    1 local scan while the pen is in range, 2 high noise).
 * Refused (gate G-TSP-FW, not implemented): fw_update, run_force_calibration,
 * the tsp test result / disassemble count NVM writes, pressure calibration
 * and every factory command.
 *  - hw6 (only with the DT opt-in samsung,hw6-touch-lp, which needs hw2 and
 *    samsung,touch-follow-display; Documentation/crownlte/hardware-6.md
 *    section 1): the 4.9 low-power mode and wake gestures. The sec cmds
 *    spay_enable, aod_enable, singletap_enable, set_aod_rect, get_aod_rect,
 *    set_lowpower_mode as 4.9; the sponge library parameters (SPONGE_WRITE_
 *    PARAM 0x91 at offset 0 flags / 2 AOD rect / 0x10 UTC, NOTIFY 0x93, the
 *    rect read 0x92); at the screen off with a gesture enabled the 4.9
 *    low-power entry instead of SENSE_OFF: WAKEUP_GESTURE_MODE (0x39),
 *    LPM_AOD_OFF_ON (0x9B), SET_POWER_MODE (0xE4) 1 read back,
 *    CLEAR_EVENT_STACK (0x62), the IRQ as a wake source; the screen on
 *    leaves it (SET_POWER_MODE 0 read back). All IC RAM, volatile; the
 *    gesture events are reported as 4.9 (KEY_POWER in low power,
 *    KEY_BLACK_UI_GESTURE 0x1c7 awake). No PMIC access.
 *
 * Like 4.9 on this bus (DT samsung,stop-after-trans), every register read is
 * sent as two separate transfers: the 1-byte opcode write ends with STOP,
 * then the data read.
 */

#include <linux/bitops.h>
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/property.h>
#include <linux/ratelimit.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <linux/crownlte_sec_class.h>
#include <linux/crownlte_touch_pen.h>
#include <soc/samsung/crownlte_loglimit.h>
#include <linux/workqueue.h>
#include <soc/samsung/acpm_mfd.h>
#include <soc/samsung/crownlte-max77705-pmic.h>
#include <soc/samsung/exynos9810-sleep.h>
#include <soc/samsung/exynos9810-display-model.h>
#include <soc/samsung/exynos9810-touch-lp-model.h>
#include <linux/notifier.h>
#include <linux/pm.h>
#include <linux/pm_wakeup.h>
#include <linux/timekeeping.h>

#define SEC_TS_DRV_NAME			"sec_ts"
/* 4.9 sec_ts.c:2501 input_dev->name, kept so userspace sees the 4.9 name. */
#define SEC_TS_INPUT_NAME		"sec_touchscreen"

/* Opcodes, 4.9 y771/sec_ts.h:202-284 */
#define SEC_TS_CMD_SENSE_ON		0x10
#define SEC_TS_CMD_SENSE_OFF		0x11	/* sleep-2 screen off, 4.9 sec_ts.h:200 */
#define SEC_TS_READ_FIRMWARE_INTEGRITY	0x21
#define SEC_TS_READ_DEVICE_ID		0x22
#define SEC_TS_READ_PANEL_INFO		0x23
#define SEC_TS_CMD_SET_TOUCHFUNCTION	0x30	/* write = set, read = get */
#define SET_TS_CMD_SET_CHARGER_MODE	0x32	/* 4.9 y771 sec_ts.h */
#define SEC_TS_CMD_SET_COVERTYPE	0x38
#define SEC_TS_CMD_EDGE_DEADZONE	0xE5
#define SEC_TS_CMD_SET_TOUCHABLE_AREA	0xED
#define SEC_TS_CMD_SET_BRUSH_MODE	0xEF
#define SEC_TS_CMD_SET_SPENMODE		0xF3
/* hw6: low-power mode and the sponge library, 4.9 y771 sec_ts.h:223-301 */
#define SEC_TS_CMD_WAKEUP_GESTURE_MODE	0x39
#define SEC_TS_CMD_CLEAR_EVENT_STACK	0x62
#define SEC_TS_CMD_SPONGE_GET_INFO	0x90
#define SEC_TS_CMD_SPONGE_WRITE_PARAM	0x91
#define SEC_TS_CMD_SPONGE_READ_PARAM	0x92
#define SEC_TS_CMD_SPONGE_NOTIFY_PACKET	0x93
#define SEC_TS_CMD_LPM_AOD_OFF_ON	0x9B
#define SEC_TS_CMD_SET_POWER_MODE	0xE4
#define SEC_TS_SPONGE_OFF_MODE		0x00	/* sponge flags (4.9 lowpower_mode) */
#define SEC_TS_SPONGE_OFF_AOD_RECT	0x02	/* w, h, x, y: u16 LE each */
#define SEC_TS_SPONGE_OFF_UTC		0x10	/* u32 LE seconds */
#define SEC_TS_SPONGE_INFO_LEN		10
#define SEC_TS_PMODE_TRIES		5	/* 4.9 retry_pmode */
#define SEC_TS_PMODE_WAIT_MS		50	/* 4.9 sec_ts_delay(50) */
#define SEC_TS_LP_WAKE_MS		500	/* 4.9 wake_lock_timeout */
#define SEC_TS_STORM_BACKOFF_MS		1000	/* r1 S6: storm guard recovery */
#define SEC_TS_STORM_BACKOFF_MAX_MS	300000
/* 4.9 include/uapi/linux/input-event-codes.h:527 (free in 6.12) */
#define SEC_TS_KEY_BLACK_UI_GESTURE	0x1c7
#define SEC_TS_BIT_SETFUNC_COVER	BIT(2)
#define SEC_TS_BIT_SETFUNC_GLOVE	BIT(3)
#define SEC_TS_CHARGER_MODE_NO		BIT(0)
#define SEC_TS_CHARGER_MODE_WIRELESS	BIT(2)
#define SEC_TS_CHARGER_MODE_PACK	BIT(3)
#define SEC_TS_READ_ID			0x52
#define SEC_TS_READ_BOOT_STATUS		0x55
#define SEC_TS_READ_ONE_EVENT		0x60
#define SEC_TS_READ_ALL_EVENT		0x61
#define SEC_TS_READ_FW_VERSION		0xA3
#define SEC_TS_READ_PARA_VERSION	0xA4
#define SEC_TS_READ_IMG_VERSION		0xA5
#define SEC_TS_READ_TS_STATUS		0xAF

/* 4.9 y771/sec_ts.h:324-414 */
#define SEC_TS_STATUS_BOOT_MODE		0x10
#define SEC_TS_STATUS_APP_MODE		0x20
#define TOUCH_SYSTEM_MODE_FLASH		4
#define SEC_TS_EVENT_BUFF_SIZE		8
#define SEC_TS_COORDINATE_EVENT		0
#define SEC_TS_STATUS_EVENT		1
#define SEC_TS_GESTURE_EVENT		2
#define SEC_TS_ACTION_PRESS		1
#define SEC_TS_ACTION_MOVE		2
#define SEC_TS_ACTION_RELEASE		3
#define SEC_TS_TOUCHTYPE_NORMAL		0
#define SEC_TS_TOUCHTYPE_GLOVE		3
#define SEC_TS_TOUCHTYPE_PALM		5
#define SEC_TS_TOUCHTYPE_WET		6
#define TYPE_STATUS_EVENT_ERR		1
#define TYPE_STATUS_EVENT_INFO		2
#define TYPE_STATUS_EVENT_VENDOR_INFO	7
#define SEC_TS_ACK_BOOT_COMPLETE	0x00
#define SEC_TS_ERR_EVENT_QUEUE_FULL	0x01
#define SEC_TS_ERR_EVENT_ESD		0x02
/* TOUCH | PALM | WET, 4.9 SEC_TS_DEFAULT_ENABLE_BIT_SETFUNC */
#define SEC_TS_DEFAULT_SETFUNC		(BIT(0) | BIT(5) | BIT(6))

#define SEC_TS_MAX_TOUCH		10	/* 4.9 MAX_SUPPORT_TOUCH_COUNT */
#define SEC_TS_MAX_EVENTS		32	/* 4.9 sec_ts.c:958 MAX_EVENT_COUNT */
#define SEC_TS_I2C_RETRY		3	/* 4.9 SEC_TS_I2C_RETRY_CNT */
#define SEC_TS_BURST_MAX		256	/* 4.9 default sec,i2c-burstmax */
#define SEC_TS_IDLE_IRQ_LIMIT		1000	/* consecutive IRQs without events */
#define SEC_TS_LOG_TOUCHES		32	/* first N press/release logged */
#define SEC_TS_SELFTEST_MS		109000
#define SEC_TS_WAIT_RETRY		100	/* 4.9 SEC_TS_WAIT_RETRY_CNT, x 20 ms */
#define SEC_TS_MAX_POWER_ON		2	/* power-on sequences per boot */
#define SEC_TS_CMD_STR_LEN		256	/* 4.9 SEC_CMD_STR_LEN */
#define SEC_TS_CMD_RESULT_LEN		(SEC_TS_CMD_STR_LEN + 64)
#define SEC_TS_CMD_PARAM_NUM		8	/* 4.9 SEC_CMD_PARAM_NUM */
#define SEC_TS_CMD_MAX_QUEUE		10	/* 4.9 SEC_CMD_MAX_QUEUE */
#define SEC_TS_CMD_WAIT_MS		5000	/* cmd_result waits for a dispatch */

enum sec_ts_state {
	SEC_TS_ABSENT,		/* no ACK: IC not powered or not there */
	SEC_TS_REFUSED,		/* IC answers but firmware is not usable */
	SEC_TS_FAILED,		/* setup command failed */
	SEC_TS_RUNNING,
};

static const char * const sec_ts_state_names[] = {
	[SEC_TS_ABSENT] = "absent",
	[SEC_TS_REFUSED] = "refused",
	[SEC_TS_FAILED] = "failed",
	[SEC_TS_RUNNING] = "running",
};

struct sec_ts {
	struct i2c_client *client;
	struct input_dev *input;
	struct gpio_desc *irq_gpio;
	struct mutex i2c_lock;		/* one command + data pair at a time */
	struct mutex event_lock;	/* IRQ thread vs. self-test */
	struct delayed_work selftest_work;
	enum sec_ts_state state;
	bool selftest;
	bool power_ctl;			/* DT samsung,acpm-touch-power */
	bool powered;			/* rails on (by this driver) */
	int power_err;			/* last power-on result */

	u8 device_id[5];
	u8 img_ver[4], core_ver[4], para_ver[4];
	u8 touch_func[2];
	u16 max_x, max_y;		/* IC panel info, 0 if not reported */
	u8 tx_count, rx_count;
	bool irq_disabled;

	u8 *buf;			/* SEC_TS_MAX_EVENTS * 8, DMA-safe */
	u8 cmd;				/* opcode byte, DMA-safe via kzalloc */
	u8 wbuf[11];			/* opcode + up to 10 bytes (hw6 sponge rect) */

	/* statistics, updated under event_lock */
	unsigned int irqs, idle_irqs, idle_run, overflows, i2c_errors;
	unsigned int press, move, release, status_events, gesture_events;
	unsigned int ic_resets, logged;
	unsigned int writes_sense_on, writes_touchfunc, refused;
	unsigned int writes_sense_off;

	/*
	 * crownlte sleep-2: DT samsung,touch-follow-display: sensing stops at
	 * the screen off and restarts at the screen on (display notifier, as
	 * 4.9's FB blank notifier), and around a system sleep (PM callbacks).
	 */
	bool follow_display;
	bool want_off;			/* screen off (display notifier) */
	bool pm_suspended;		/* system suspend */
	bool sense_off;			/* SENSE_OFF acknowledged by the IC */
	bool scr_irq_off;		/* IRQ disabled for the screen */
	struct mutex screen_lock;	/* screen off/on vs. PM callbacks */
	struct notifier_block disp_nb;
	struct delayed_work screen_work;	/* retry of a failed SENSE_OFF/ON */
	unsigned int screen_retries;
	unsigned int screen_offs, screen_ons, screen_errs;
	atomic_t ic_reset_off;		/* int12: IC reset seen while the screen was off */
	bool state_stopping;		/* int12: shutdown: no screen apply any more (screen_lock) */
	bool disp_hooked;		/* int12: notifier registered (unhook once) */
	/*
	 * int12 r1 (Sol S1): the runtime modes may not be what the IC holds
	 * (a restore write failed, from the screen on or the IC-reset path):
	 * retried by screen_work while sensing is on, independently of the
	 * SENSE_OFF/ON state, at 100 ms doubling up to 5 s (never given up).
	 * Set from the IRQ thread too, hence atomic.
	 */
	atomic_t modes_dirty;
	unsigned int modes_retries, modes_errs;	/* screen_lock */
	bool screen_dead;		/* int12 r1: unhooked: the IRQ thread queues no screen work */
	unsigned long active;		/* bitmap of slots down */

	/* hw2 (DT samsung,hw2-touch-cmd): runtime modes, under mode_lock */
	bool hw2;			/* opt-in, fixed at probe */
	bool hw2_live;			/* hw2 paths active (mode_lock) */
	struct mutex mode_lock;
	struct device *sec_dev;		/* /sys/class/sec/tsp */
	bool glove, flip_enable, dead_zone_set;
	u8 cover_cmd, charger_mode, dead_zone, touchable_area, brush_mode;
	int cover_type;
	u8 spen_mode;			/* last written SET_SPENMODE */
	bool spen_valid;		/* spen_mode is what the IC holds */
	struct work_struct spen_work;
	unsigned int writes_mode;

	/*
	 * hw2: the 4.9 sec_cmd engine (USE_SEC_CMD_QUEUE), under cmd_lock,
	 * separate from the hardware mode_lock: one command "running" at a
	 * time; commands that do not call 4.9 sec_cmd_set_cmd_exit() (info
	 * reads) stay running until cmd_result is read; later commands queue.
	 */
	struct mutex cmd_lock;
	struct work_struct cmd_work;
	char cmd_queue[SEC_TS_CMD_MAX_QUEUE][SEC_TS_CMD_STR_LEN];
	unsigned int q_head, q_len;
	/*
	 * Sol R2-S1: cmd_running = a command owns the interface (dispatched,
	 * or awaiting its result read); cmd_executing = its dispatch is in
	 * progress (result not yet published). A cmd_result read waits for
	 * the dispatch, then consumes and releases that command.
	 */
	bool cmd_running, cmd_executing, cmd_dead;
	/*
	 * Sol R4 (R3-S2): cmd_running was set by an exit for the next queued
	 * command, which the work has not taken yet. Released if that queue
	 * is discarded (overflow).
	 */
	bool cmd_reserved;
	wait_queue_head_t cmd_wq;
	int cmd_state;
	char cmd_result[SEC_TS_CMD_RESULT_LEN];

	/*
	 * hw6 (DT samsung,hw6-touch-lp): the 4.9 low-power mode and wake
	 * gestures. hw6 = opt-in (the commands exist); hw6_lp = it can run
	 * (hw2 commands, sleep-2 screen notifier, set at the probe end);
	 * use_sponge = the IC's sponge library matched the model (4.9
	 * sec_ts_check_custom_library()).
	 */
	bool hw6, hw6_lp, use_sponge, force_key;
	u8 sponge_info[SEC_TS_SPONGE_INFO_LEN];
	/*
	 * r1 S1: the wanted configuration, written by the commands and read
	 * by the screen work, both under screen_lock (the commands take it
	 * before mode_lock), so an entry never mixes old and new settings.
	 */
	u8 lp_mode;			/* 4.9 lowpower_mode (READ_ONCE elsewhere) */
	int rect[4];			/* AOD rect w, h, x, y */
	u16 coord_max_x, coord_max_y;	/* 4.9 sec,max_coords - 1 (default AOD rect) */
	/* screen_lock: the e9810_tlp_state of the IC */
	bool lp_ic, lp_ok, wake_on;
	unsigned int ic_flags;		/* r1 S1: the flags of the verified entry (r2: or STALE) */
	int aod_ic;			/* r1 S1: 0x9B last written, -1 unknown */
	bool rect_dirty;		/* r1 S4: the rect not confirmed in the IC */
	bool lp_fallback;		/* r1 S2: low power given up until the screen on */
	unsigned int susp_fails;	/* r1 S2: refused suspends this screen off (int14 r1) */
	unsigned int susp_refusals, fallbacks;
	int wake_bit;			/* PMU 0x60c bit required by sleep-1, else < 0 */
	bool lp_active;			/* lp_ok, for the IRQ thread and commands (READ_ONCE) */
	bool lp_drop_coords;		/* an IC reset in low power: until the IRQ goes off */
	struct e9810_dt2w dt2w;		/* event_lock */
	unsigned int scrub_id, scrub_x, scrub_y;	/* event_lock (4.9 scrub_pos) */
	int home_down;			/* r1 S5: KEY_HOMEPAGE held (event_lock) */
	/* r1 S6: the storm guard's mask (irq_disabled, event_lock) and its recovery */
	struct delayed_work storm_work;
	unsigned int storm_backoff_ms, storm_trips, storm_recoveries;
	unsigned int lp_entries, lp_exits, lp_errs, lp_syncs, wake_errs, writes_lp;
	unsigned int g_spay, g_aod, g_single, g_power, g_force;
};

/*
 * Allowlists. A read is "write opcode, STOP, read data"; the opcode byte is
 * the only byte the host sends. 0x60/0x61 pop events from the IC's RAM
 * event queue (4.9 does this in every interrupt). Everything else is a
 * status/ID/version query.
 */
static bool sec_ts_read_allowed(const struct sec_ts *ts, u8 op, int len)
{
	switch (op) {
	case SEC_TS_CMD_SET_POWER_MODE:		/* hw6: power mode read back */
		return ts->hw6 && len == 1;
	case SEC_TS_CMD_SPONGE_GET_INFO:	/* hw6: 4.9 sec_ts_check_custom_library() */
		return ts->hw6 && len == SEC_TS_SPONGE_INFO_LEN;
	case SEC_TS_CMD_SPONGE_READ_PARAM:	/* hw6: get_aod_rect, after the 0x92 address write */
		return ts->hw6 && len == 8;
	case SEC_TS_READ_FIRMWARE_INTEGRITY:
	case SEC_TS_READ_DEVICE_ID:
	case SEC_TS_READ_PANEL_INFO:
	case SEC_TS_CMD_SET_TOUCHFUNCTION:
	case SEC_TS_READ_ID:
	case SEC_TS_READ_BOOT_STATUS:
	case SEC_TS_READ_ONE_EVENT:
	case SEC_TS_READ_ALL_EVENT:
	case SEC_TS_READ_FW_VERSION:
	case SEC_TS_READ_PARA_VERSION:
	case SEC_TS_READ_IMG_VERSION:
	case SEC_TS_READ_TS_STATUS:
		return true;
	default:
		return false;
	}
}

static bool sec_ts_write_allowed(const struct sec_ts *ts, u8 op, const u8 *d, int len)
{
	switch (op) {
	/*
	 * hw6 (samsung,hw6-touch-lp): the 4.9 low-power and sponge library
	 * commands, in the exact shapes 4.9 sends them.
	 */
	case SEC_TS_CMD_WAKEUP_GESTURE_MODE:
		return ts->hw6 && len == 1;
	case SEC_TS_CMD_LPM_AOD_OFF_ON:
		return ts->hw6 && len == 1 && d[0] <= E9810_LP_AOD_ON;
	case SEC_TS_CMD_SET_POWER_MODE:
		return ts->hw6 && len == 1 && d[0] <= 1;
	case SEC_TS_CMD_CLEAR_EVENT_STACK:
	case SEC_TS_CMD_SPONGE_NOTIFY_PACKET:
		return ts->hw6 && len == 0;
	case SEC_TS_CMD_SPONGE_WRITE_PARAM:	/* offset u16 LE, then the value */
		return ts->hw6 && len >= 2 && d[1] == 0 &&
		       ((d[0] == SEC_TS_SPONGE_OFF_MODE && len == 3) ||
			(d[0] == SEC_TS_SPONGE_OFF_AOD_RECT && len == 10) ||
			(d[0] == SEC_TS_SPONGE_OFF_UTC && len == 6));
	case SEC_TS_CMD_SPONGE_READ_PARAM:	/* the read address: the AOD rect only */
		return ts->hw6 && len == 2 && d[0] == SEC_TS_SPONGE_OFF_AOD_RECT && d[1] == 0;
	case SEC_TS_CMD_SENSE_ON:
	case SEC_TS_CMD_SENSE_OFF:	/* sleep-2 screen off (4.9 sec_ts.h:200) */
		return len == 0;
	case SEC_TS_CMD_SET_TOUCHFUNCTION:
		return len == 2;
	case SET_TS_CMD_SET_CHARGER_MODE:	/* hw2, 4.9 normal-path mode commands */
	case SEC_TS_CMD_SET_COVERTYPE:
	case SEC_TS_CMD_EDGE_DEADZONE:
	case SEC_TS_CMD_SET_TOUCHABLE_AREA:
	case SEC_TS_CMD_SET_BRUSH_MODE:
	case SEC_TS_CMD_SET_SPENMODE:
		return ts->hw2 && len == 1;	/* only with samsung,hw2-touch-cmd */
	default:
		return false;
	}
}

static struct crownlte_loglimit sec_ts_mode_ll =
	CROWNLTE_LOGLIMIT_INIT("sec_ts mode writes", 64);
/* integration-12: SENSE_ON/OFF and touch-function writes (probe, IC reset, every screen off/on) */
static struct crownlte_loglimit sec_ts_sense_ll =
	CROWNLTE_LOGLIMIT_INIT("sec_ts sensing / touch-function writes", 32);
/* integration-12: the sleep-2 "sensing off/on" lines, one per screen off/on */
static struct crownlte_loglimit sec_ts_screen_ll =
	CROWNLTE_LOGLIMIT_INIT("sec_ts sensing follows the screen", 32);

/* hw6: the low-power / sponge opcodes (rate-limited with the sensing writes) */
static bool sec_ts_lp_op(u8 op)
{
	switch (op) {
	case SEC_TS_CMD_WAKEUP_GESTURE_MODE:
	case SEC_TS_CMD_CLEAR_EVENT_STACK:
	case SEC_TS_CMD_SPONGE_WRITE_PARAM:
	case SEC_TS_CMD_SPONGE_READ_PARAM:
	case SEC_TS_CMD_SPONGE_NOTIFY_PACKET:
	case SEC_TS_CMD_LPM_AOD_OFF_ON:
	case SEC_TS_CMD_SET_POWER_MODE:
		return true;
	default:
		return false;
	}
}

static int sec_ts_xfer_one(struct sec_ts *ts, struct i2c_msg *msg)
{
	int ret = i2c_transfer(ts->client->adapter, msg, 1);

	if (ret == 1)
		return 0;
	return ret < 0 ? ret : -EIO;
}

static int sec_ts_read(struct sec_ts *ts, u8 op, u8 *data, int len)
{
	struct i2c_msg wr = {
		.addr = ts->client->addr, .flags = 0, .len = 1, .buf = &ts->cmd,
	};
	struct i2c_msg rd = {
		.addr = ts->client->addr, .flags = I2C_M_RD, .len = len,
		.buf = ts->buf,
	};
	int retry, ret = -EIO;

	if (!sec_ts_read_allowed(ts, op, len) || len <= 0 ||
	    len > SEC_TS_MAX_EVENTS * SEC_TS_EVENT_BUFF_SIZE ||
	    len > SEC_TS_BURST_MAX) {
		ts->refused++;
		dev_err(&ts->client->dev, "refused read op %#04x len %d\n", op, len);
		return -EPERM;
	}

	mutex_lock(&ts->i2c_lock);
	for (retry = 0; retry < SEC_TS_I2C_RETRY; retry++) {
		ts->cmd = op;
		ret = sec_ts_xfer_one(ts, &wr);
		if (!ret)
			ret = sec_ts_xfer_one(ts, &rd);
		if (!ret)
			break;
		usleep_range(1000, 1100);
	}
	if (!ret)
		memcpy(data, ts->buf, len);
	else
		ts->i2c_errors++;
	mutex_unlock(&ts->i2c_lock);

	return ret;
}

static int sec_ts_write(struct sec_ts *ts, u8 op, const u8 *data, int len)
{
	struct i2c_msg wr = {
		.addr = ts->client->addr, .flags = 0, .len = len + 1,
		.buf = ts->wbuf,
	};
	int retry, ret = -EIO;

	if (len < 0 || len >= sizeof(ts->wbuf) || (len && !data) ||
	    !sec_ts_write_allowed(ts, op, data, len)) {
		ts->refused++;
		dev_err(&ts->client->dev, "refused write op %#04x len %d\n", op, len);
		return -EPERM;
	}

	mutex_lock(&ts->i2c_lock);
	ts->wbuf[0] = op;
	if (len)
		memcpy(&ts->wbuf[1], data, len);
	for (retry = 0; retry < SEC_TS_I2C_RETRY; retry++) {
		ret = sec_ts_xfer_one(ts, &wr);
		if (!ret)
			break;
		usleep_range(1000, 1100);
	}
	if (ret)
		ts->i2c_errors++;
	else if (op == SEC_TS_CMD_SENSE_ON)
		ts->writes_sense_on++;
	else if (op == SEC_TS_CMD_SENSE_OFF)
		ts->writes_sense_off++;
	else if (op == SEC_TS_CMD_SET_TOUCHFUNCTION)
		ts->writes_touchfunc++;
	else if (sec_ts_lp_op(op))
		ts->writes_lp++;
	else
		ts->writes_mode++;
	mutex_unlock(&ts->i2c_lock);

	/*
	 * Routine successful writes are rate limited: the S Pen hook writes on
	 * every hover in/out (hw2); integration-12: every screen off/on writes
	 * SENSE_OFF/SENSE_ON and the reinit modes (sleep-2 + hw2). Failures are
	 * always logged.
	 */
	if (!ret && !crownlte_loglimit(op == SEC_TS_CMD_SENSE_ON || op == SEC_TS_CMD_SENSE_OFF ||
				       op == SEC_TS_CMD_SET_TOUCHFUNCTION || sec_ts_lp_op(op) ?
				       &sec_ts_sense_ll : &sec_ts_mode_ll))
		return ret;
	if (len)
		dev_info(&ts->client->dev, "wrote op %#04x data %*ph: %d\n", op,
			 len, data, ret);
	else
		dev_info(&ts->client->dev, "wrote op %#04x: %d\n", op, ret);
	return ret;
}

static const char *sec_ts_family(u8 img0)
{
	/* 4.9 sec_ts_fn.c get_chip_name() */
	switch (img0) {
	case 0x02: return "MC44";
	case 0x05: return "A552";
	case 0x09: return "Y661";
	case 0x10: return "Y761";
	case 0x17: return "Y771";
	default: return "unknown";
	}
}

static int sec_ts_read_versions(struct sec_ts *ts)
{
	int ret;

	/* 4.9 sec_ts_fw.c:146-174 sec_ts_save_version_of_ic() */
	ret = sec_ts_read(ts, SEC_TS_READ_IMG_VERSION, ts->img_ver, 4);
	if (!ret)
		ret = sec_ts_read(ts, SEC_TS_READ_FW_VERSION, ts->core_ver, 4);
	if (!ret)
		ret = sec_ts_read(ts, SEC_TS_READ_PARA_VERSION, ts->para_ver, 4);
	return ret;
}

/*
 * Every finger up (event_lock held). r1 S5: a gesture-held key too (4.9
 * sec_ts_locked_release_all_finger() releases KEY_HOMEPAGE): an IC reset,
 * a queue overflow, the IRQ going off or a low-power entry/exit would
 * otherwise discard its release.
 */
static void sec_ts_release_all(struct sec_ts *ts)
{
	int i;

	if (!ts->input)
		return;
	for (i = 0; i < SEC_TS_MAX_TOUCH; i++) {
		if (!test_and_clear_bit(i, &ts->active))
			continue;
		input_mt_slot(ts->input, i);
		input_mt_report_slot_inactive(ts->input);
	}
	input_mt_sync_frame(ts->input);
	if (ts->hw6 && e9810_gesture_release(&ts->home_down))
		input_report_key(ts->input, KEY_HOMEPAGE, 0);
	input_sync(ts->input);
}

static void sec_ts_coord_event(struct sec_ts *ts, const u8 *ev)
{
	struct device *dev = &ts->client->dev;
	/* 4.9 struct sec_ts_event_coordinate (sec_ts.h:664), LSB-first fields */
	unsigned int tid = ((ev[0] >> 2) & 0xf) - 1;
	unsigned int action = (ev[0] >> 6) & 0x3;
	unsigned int x = (ev[1] << 4) | (ev[3] >> 4);
	unsigned int y = (ev[2] << 4) | (ev[3] & 0xf);
	unsigned int major = ev[4], minor = ev[5];
	unsigned int ttype = ((ev[6] >> 6) << 2) | (ev[7] >> 6);

	if (tid >= SEC_TS_MAX_TOUCH)
		return;		/* hover id or tid 0 */
	/* hw6: an IC reset in low power: sensing with the screen off until the IRQ is off */
	if (READ_ONCE(ts->lp_drop_coords))
		return;
	if (ttype != SEC_TS_TOUCHTYPE_NORMAL && ttype != SEC_TS_TOUCHTYPE_PALM &&
	    ttype != SEC_TS_TOUCHTYPE_WET && ttype != SEC_TS_TOUCHTYPE_GLOVE)
		return;		/* 4.9 sec_ts.c:1202-1205 */

	input_mt_slot(ts->input, tid);
	if (action == SEC_TS_ACTION_RELEASE) {
		input_mt_report_slot_inactive(ts->input);
		clear_bit(tid, &ts->active);
		ts->release++;
		if (ts->logged < SEC_TS_LOG_TOUCHES) {
			ts->logged++;
			dev_info(dev, "[R] tID:%u x:%u y:%u\n", tid, x, y);
		}
		return;
	}
	if (action != SEC_TS_ACTION_PRESS && action != SEC_TS_ACTION_MOVE)
		return;

	input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, true);
	input_report_abs(ts->input, ABS_MT_POSITION_X, x);
	input_report_abs(ts->input, ABS_MT_POSITION_Y, y);
	input_report_abs(ts->input, ABS_MT_TOUCH_MAJOR, major);
	input_report_abs(ts->input, ABS_MT_TOUCH_MINOR, minor);
	set_bit(tid, &ts->active);
	if (action == SEC_TS_ACTION_MOVE) {
		ts->move++;
		return;
	}
	ts->press++;
	if (ts->logged < SEC_TS_LOG_TOUCHES) {
		ts->logged++;
		dev_info(dev, "[P] tID:%u x:%u y:%u major:%u minor:%u type:%u\n",
			 tid, x, y, major, minor, ttype);
	}
}

static int sec_ts_reapply_modes(struct sec_ts *ts, bool ic_reset);

static void sec_ts_status_event(struct sec_ts *ts, const u8 *ev)
{
	static DEFINE_RATELIMIT_STATE(rs, 5 * HZ, 10);
	struct device *dev = &ts->client->dev;
	unsigned int stype = (ev[0] >> 2) & 0xf;
	int ret;

	ts->status_events++;
	if (stype && __ratelimit(&rs))
		dev_info(dev, "status event %8ph\n", ev);

	/* 4.9 sec_ts.c:1063-1073: IC watchdog reset -> SENSE_ON + reinit */
	if (stype == TYPE_STATUS_EVENT_INFO && ev[1] == SEC_TS_ACK_BOOT_COMPLETE &&
	    ev[2] == 0x20) {
		ts->ic_resets++;
		sec_ts_release_all(ts);
		/*
		 * integration-12 (sleep-2 + hw2): the reset handler respects the
		 * screen. With the screen off (or a system suspend) wanted, no
		 * SENSE_ON: the reset may have undone a SENSE_OFF, so the screen
		 * work sends it again (the IRQ thread must not take screen_lock:
		 * the screen path disables this IRQ under it). The modes are
		 * restored either way (volatile in the IC); the screen on also
		 * re-sends them after its SENSE_ON.
		 */
		if (ts->follow_display &&
		    (READ_ONCE(ts->want_off) || READ_ONCE(ts->pm_suspended))) {
			dev_warn(dev, "IC reset reported with the screen off: touch functions restored, sensing stays off\n");
			atomic_set(&ts->ic_reset_off, 1);
			/*
			 * hw6: in low power the IC now senses with the screen off
			 * and the IRQ on: no coordinates, and the screen work at
			 * once, also over a pending retry (touch-lp model S).
			 */
			if (READ_ONCE(ts->lp_active))
				WRITE_ONCE(ts->lp_drop_coords, true);
			if (!READ_ONCE(ts->screen_dead)) {
				if (READ_ONCE(ts->hw6_lp))
					mod_delayed_work(system_freezable_wq, &ts->screen_work, 0);
				else
					queue_delayed_work(system_freezable_wq, &ts->screen_work, 0);
			}
		} else {
			dev_warn(dev, "IC reset reported, re-sending SENSE_ON and touch functions\n");
			sec_ts_write(ts, SEC_TS_CMD_SENSE_ON, NULL, 0);
		}
		/* a confirmed IC reset: the IC is back in global pen scan (Sol S2) */
		ret = ts->hw2 ? sec_ts_reapply_modes(ts, true) :	/* incl. SET_TOUCHFUNCTION */
			sec_ts_write(ts, SEC_TS_CMD_SET_TOUCHFUNCTION, ts->touch_func, 2);
		/* int12 r1 (Sol S1): a failed restore is retried by the screen work */
		if (ret && ts->follow_display && !READ_ONCE(ts->screen_dead)) {
			atomic_set(&ts->modes_dirty, 1);
			queue_delayed_work(system_freezable_wq, &ts->screen_work, 0);
		}
		return;
	}
	if (stype == TYPE_STATUS_EVENT_ERR && ev[1] == SEC_TS_ERR_EVENT_QUEUE_FULL) {
		dev_warn(dev, "IC event queue full\n");
		sec_ts_release_all(ts);
	}
	/* 4.9 schedules a power-cycle reset on ESD; not done here. */
	if (stype == TYPE_STATUS_EVENT_ERR && ev[1] == SEC_TS_ERR_EVENT_ESD)
		dev_warn(dev, "IC reported ESD (no runtime power-cycle reset, not resetting)\n");
}

/*
 * hw6: a gesture event (4.9 sec_ts.c:1380-1490), decoded by
 * e9810_gesture_decode(); event_lock held. In low power a double tap and a
 * paired single tap report KEY_POWER; awake every gesture reports
 * KEY_BLACK_UI_GESTURE (0x1c7). int15: the 4.9 home-key haptics
 * (haptic_homekey_press/release after the mid sync of a low-power force
 * event) go through the MAX77705 owner, crownlte_max77705_haptic_homekey(),
 * which does nothing (-ENODEV) while G-HAPTIC is closed.
 */
static void sec_ts_gesture_event(struct sec_ts *ts, const u8 *ev)
{
	static DEFINE_RATELIMIT_STATE(rs, 5 * HZ, 10);
	struct input_dev *in = ts->input;
	struct e9810_gesture g = {
		.stype = (ev[0] >> 2) & 0xf, .id = ev[1],
		.d1 = ev[2], .d2 = ev[3], .d3 = ev[4],
		.lp = READ_ONCE(ts->lp_active), .scrub_id = ts->scrub_id,
		.home_down = ts->home_down,
	};
	unsigned int k;

	ts->gesture_events++;
	if (!ts->hw6)
		return;
	/* 4.9 sec_ts_lpm_single_tap_dt2w(): the pair is matched before the decode */
	if (g.stype == E9810_GST_SINGLE_TAP && g.lp)
		g.dt2w = e9810_dt2w_tap(&ts->dt2w,
					(unsigned long)jiffies64_to_msecs(get_jiffies_64()),
					(g.d1 << 4) | (g.d3 >> 4), (g.d2 << 4) | (g.d3 & 0x0f));
	k = e9810_gesture_decode(&g);
	ts->scrub_id = g.scrub_id;
	ts->home_down = ts->force_key && g.home_down;	/* the key exists only with force key */
	if (k & E9810_GK_XY) {
		ts->scrub_x = g.x;
		ts->scrub_y = g.y;
	}
	switch (g.stype) {
	case E9810_GST_SPAY:
		ts->g_spay++;
		break;
	case E9810_GST_DOUBLE_TAP:
		ts->g_aod++;
		break;
	case E9810_GST_SINGLE_TAP:
		ts->g_single++;
		break;
	case E9810_GST_FORCE:
		ts->g_force++;
		break;
	}
	if (k & E9810_GK_POWER)
		ts->g_power++;
	if (__ratelimit(&rs))
		dev_info(&ts->client->dev, "gesture type %u id %u%s: scrub %u%s\n",
			 g.stype, g.id, g.lp ? " (low power)" : "", g.scrub_id,
			 k & E9810_GK_POWER ? ", KEY_POWER" :
			 k & E9810_GK_BLACK_UI ? ", KEY_BLACK_UI_GESTURE" : "");
	if (k & E9810_GK_POWER) {
		input_report_key(in, KEY_POWER, 1);
		input_sync(in);
		input_report_key(in, KEY_POWER, 0);
		input_sync(in);
	}
	if (k & E9810_GK_HOME_UP)
		input_report_key(in, KEY_HOMEPAGE, 0);
	if (k & E9810_GK_HOME_DOWN)
		input_report_key(in, KEY_HOMEPAGE, 1);
	if (k & E9810_GK_BLACK_UI)
		input_report_key(in, SEC_TS_KEY_BLACK_UI_GESTURE, 1);
	if (k & E9810_GK_SYNC_MID)
		input_sync(in);
	/* 4.9 sec_ts.c:1463/1469: low-power force home key -> haptic_homekey_release/press */
	if (g.stype == E9810_GST_FORCE && g.lp && (k & E9810_GK_SYNC_MID))
		crownlte_max77705_haptic_homekey(!!(k & E9810_GK_HOME_DOWN));
	/* 4.9: after every gesture event */
	input_sync(in);
	input_report_key(in, SEC_TS_KEY_BLACK_UI_GESTURE, 0);
}

/* Returns the number of events handled, 0 for an empty queue, or -errno. */
static int sec_ts_read_events(struct sec_ts *ts)
{
	u8 ev[SEC_TS_MAX_EVENTS][SEC_TS_EVENT_BUFF_SIZE];
	unsigned int left, i;
	int ret;

	ret = sec_ts_read(ts, SEC_TS_READ_ONE_EVENT, ev[0], SEC_TS_EVENT_BUFF_SIZE);
	if (ret)
		return ret;
	if (!ev[0][0])
		return 0;

	left = ev[0][7] & 0x3f;
	if (left > SEC_TS_MAX_EVENTS - 1) {
		/*
		 * 4.9 sends CLEAR_EVENT_STACK here. Instead handle the one event
		 * already popped; the level IRQ stays asserted and each further
		 * READ_ONE_EVENT pops one more until the backlog fits.
		 */
		ts->overflows++;
		left = 0;
	} else if (left) {
		ret = sec_ts_read(ts, SEC_TS_READ_ALL_EVENT, ev[1],
				  left * SEC_TS_EVENT_BUFF_SIZE);
		if (ret)
			return ret;
	}

	for (i = 0; i <= left; i++) {
		switch (ev[i][0] & 0x3) {
		case SEC_TS_COORDINATE_EVENT:
			sec_ts_coord_event(ts, ev[i]);
			break;
		case SEC_TS_STATUS_EVENT:
			sec_ts_status_event(ts, ev[i]);
			break;
		case SEC_TS_GESTURE_EVENT:
			sec_ts_gesture_event(ts, ev[i]);
			break;
		default:
			break;
		}
	}
	input_mt_sync_frame(ts->input);
	input_sync(ts->input);

	return left + 1;
}

static irqreturn_t sec_ts_irq_thread(int irq, void *data)
{
	struct sec_ts *ts = data;
	int n;

	/* hw6: 4.9 wake_lock_timeout(500 ms) for an event in low power */
	if (READ_ONCE(ts->lp_active))
		pm_wakeup_dev_event(&ts->client->dev, SEC_TS_LP_WAKE_MS, false);
	mutex_lock(&ts->event_lock);
	ts->irqs++;
	n = sec_ts_read_events(ts);
	if (n > 0) {
		ts->idle_run = 0;
		/* r1 S6: real events after a recovery: the next trip starts at 1 s */
		if (ts->storm_backoff_ms > SEC_TS_STORM_BACKOFF_MS)
			ts->storm_backoff_ms = SEC_TS_STORM_BACKOFF_MS;
	} else {
		ts->idle_irqs++;
		if (++ts->idle_run >= SEC_TS_IDLE_IRQ_LIMIT && !ts->irq_disabled) {
			ts->irq_disabled = true;
			disable_irq_nosync(irq);
			ts->storm_trips++;
			dev_err(&ts->client->dev,
				"%u consecutive interrupts without events (last %d), IRQ disabled%s\n",
				ts->idle_run, n, READ_ONCE(ts->hw6_lp) ?
				" (hw6: wake disarmed, recovery scheduled)" : "");
			/*
			 * r1 S6 (hw6): the mask is part of the low-power state: the
			 * screen work disarms the wake at once (an asserted line must
			 * not keep waking or aborting a sleep), and the IRQ comes
			 * back after a bounded back-off. Without hw6: int13 (masked
			 * for the boot).
			 */
			if (READ_ONCE(ts->hw6_lp) && !READ_ONCE(ts->screen_dead)) {
				mod_delayed_work(system_freezable_wq, &ts->screen_work, 0);
				mod_delayed_work(system_freezable_wq, &ts->storm_work,
						 msecs_to_jiffies(ts->storm_backoff_ms));
			}
		}
	}
	mutex_unlock(&ts->event_lock);

	return IRQ_HANDLED;
}

/*
 * r1 S6 (hw6): the storm guard's bounded recovery: the IRQ comes back after
 * 1 s, doubling per trip up to 5 min (back to 1 s once real events come),
 * then the screen work re-arms the wake. Freezable: never during a sleep.
 */
static void sec_ts_storm_work(struct work_struct *work)
{
	struct sec_ts *ts = container_of(to_delayed_work(work), struct sec_ts, storm_work);
	bool back = false;

	mutex_lock(&ts->event_lock);
	if (ts->irq_disabled && !READ_ONCE(ts->screen_dead)) {
		ts->irq_disabled = false;
		ts->idle_run = 0;
		ts->storm_recoveries++;
		ts->storm_backoff_ms = min_t(unsigned int, ts->storm_backoff_ms * 2,
					     SEC_TS_STORM_BACKOFF_MAX_MS);
		enable_irq(ts->client->irq);
		back = true;
	}
	mutex_unlock(&ts->event_lock);
	if (back) {
		dev_warn(&ts->client->dev, "storm guard: IRQ back (recovery %u, next back-off %u ms)\n",
			 ts->storm_recoveries, ts->storm_backoff_ms);
		mod_delayed_work(system_freezable_wq, &ts->screen_work, 0);
	}
}

/* 4.9 sec_ts_wait_for_ready(): consume pending status events at probe. */
static void sec_ts_drain_pending(struct sec_ts *ts)
{
	u8 ev[SEC_TS_EVENT_BUFF_SIZE];
	int i;

	for (i = 0; i < SEC_TS_MAX_EVENTS; i++) {
		if (gpiod_get_raw_value_cansleep(ts->irq_gpio))
			break;		/* line high: nothing pending */
		if (sec_ts_read(ts, SEC_TS_READ_ONE_EVENT, ev, sizeof(ev)))
			break;
		if (crownlte_loglimit(&sec_ts_screen_ll))
			dev_info(&ts->client->dev, "pending event drained: %8ph\n", ev);
		if (!ev[0])
			break;
	}
}

/*
 * Touch rails through the ACPM PMIC transport. Built-in only: the
 * exynos_acpm_* accessors are not exported to modules.
 */
#if IS_BUILTIN(CONFIG_TOUCHSCREEN_SEC_TS_Y771) && IS_ENABLED(CONFIG_EXYNOS_ACPM)
#define SEC_TS_L35_ON_VAL	(ACPM_MFD_TOUCH_L35_VSEL | ACPM_MFD_TOUCH_L35_ON)	/* 0xac */
#define SEC_TS_L43_ON_VAL	(ACPM_MFD_TOUCH_L43_VSEL | ACPM_MFD_TOUCH_L43_ON)	/* 0xf0 */

static DEFINE_MUTEX(sec_ts_power_lock);
static unsigned int sec_ts_power_ons;	/* per boot, under sec_ts_power_lock */

static int sec_ts_rail_read(u8 reg, u8 *val)
{
	return exynos_acpm_read_reg(ACPM_MFD_TYPE_PMIC, reg, val);
}

static int sec_ts_rail_update(u8 reg, u8 val)
{
	return exynos_acpm_update_reg(ACPM_MFD_TYPE_PMIC, reg, val,
				      ACPM_MFD_TOUCH_RAIL_MASK);
}

static int sec_ts_rails_read(u8 *l35, u8 *l43)
{
	return sec_ts_rail_read(ACPM_MFD_TOUCH_L35_REG, l35) ?:
	       sec_ts_rail_read(ACPM_MFD_TOUCH_L43_REG, l43);
}

static bool sec_ts_rail_ok(u8 v, u8 vsel, u8 on)
{
	u8 mode = v & ACPM_MFD_TOUCH_RAIL_MASK;

	return (v & ACPM_MFD_TOUCH_VSEL_MASK) == vsel &&
	       (mode == ACPM_MFD_TOUCH_RAIL_OFF || mode == on);
}

/* 4.9 sec_ts_power(off): avdd off, 4 ms, dvdd off. */
static void sec_ts_power_off(struct sec_ts *ts, const char *why)
{
	struct device *dev = &ts->client->dev;
	u8 l35 = 0, l43 = 0;
	int r43, r35 = -EPERM, ret;

	if (!ts->power_ctl || !ts->powered)
		return;

	mutex_lock(&sec_ts_power_lock);
	r43 = sec_ts_rail_update(ACPM_MFD_TOUCH_L43_REG, ACPM_MFD_TOUCH_RAIL_OFF);
	usleep_range(4000, 5000);
	ret = sec_ts_rail_read(ACPM_MFD_TOUCH_L43_REG, &l43);
	/* LDO35 only after LDO43 reads off (the transport checks it again) */
	if (!ret && !(l43 & ACPM_MFD_TOUCH_RAIL_MASK))
		r35 = sec_ts_rail_update(ACPM_MFD_TOUCH_L35_REG,
					 ACPM_MFD_TOUCH_RAIL_OFF);
	ret = sec_ts_rails_read(&l35, &l43);
	ts->powered = ret || ((l35 | l43) & ACPM_MFD_TOUCH_RAIL_MASK);
	mutex_unlock(&sec_ts_power_lock);

	dev_info(dev, "power off (%s): LDO43 %d, LDO35 %d; now 0x6c=%#04x 0x74=%#04x (read %d)%s\n",
		 why, r43, r35, l35, l43, ret,
		 ts->powered ? " - RAIL STILL ON" : "");
}

/* 4.9 sec_ts_power(on) + 70 ms of sec_ts_start_device(). */
static int sec_ts_power_on(struct sec_ts *ts)
{
	struct device *dev = &ts->client->dev;
	u8 l35 = 0, l43 = 0, rb = 0;
	int ret;

	mutex_lock(&sec_ts_power_lock);
	ret = sec_ts_rails_read(&l35, &l43);
	if (ret) {
		dev_err(dev, "power: rail read failed %d, not powering\n", ret);
		goto unlock;
	}
	dev_info(dev, "power: before 0x6c=%#04x 0x74=%#04x, power-ons so far %u\n",
		 l35, l43, sec_ts_power_ons);

	ret = -EINVAL;
	if (!sec_ts_rail_ok(l35, ACPM_MFD_TOUCH_L35_VSEL, ACPM_MFD_TOUCH_L35_ON) ||
	    !sec_ts_rail_ok(l43, ACPM_MFD_TOUCH_L43_VSEL, ACPM_MFD_TOUCH_L43_ON)) {
		dev_err(dev, "power: unexpected rail state (want vsel 0x2c/0x30, modes 00 or 10/11), not powering\n");
		goto unlock;
	}
	if ((l43 & ACPM_MFD_TOUCH_RAIL_MASK) && l35 != SEC_TS_L35_ON_VAL) {
		dev_err(dev, "power: LDO43 on while LDO35 off, not touching it\n");
		goto unlock;
	}
	if (l35 == SEC_TS_L35_ON_VAL && l43 == SEC_TS_L43_ON_VAL) {
		dev_info(dev, "power: both rails already on, nothing written\n");
		ts->powered = true;
		ret = 0;
		goto unlock;
	}
	if (sec_ts_power_ons >= SEC_TS_MAX_POWER_ON) {
		dev_err(dev, "power: %u power-ons this boot, no more\n",
			sec_ts_power_ons);
		ret = -EBUSY;
		goto unlock;
	}
	sec_ts_power_ons++;
	/* from here a failure leaves something to switch off */
	ts->powered = true;

	if (l35 != SEC_TS_L35_ON_VAL) {
		ret = sec_ts_rail_update(ACPM_MFD_TOUCH_L35_REG,
					 ACPM_MFD_TOUCH_L35_ON);
		usleep_range(1000, 2000);	/* 4.9 sec_ts_delay(1) */
		if (!ret)
			ret = sec_ts_rail_read(ACPM_MFD_TOUCH_L35_REG, &rb);
		if (!ret && rb != SEC_TS_L35_ON_VAL)
			ret = -EIO;
		dev_info(dev, "power: LDO35 tsp_io on: %d, 0x6c=%#04x\n", ret, rb);
		if (ret)
			goto fail;
	}

	/* LDO43 only while LDO35 reads on */
	rb = 0;
	ret = sec_ts_rail_read(ACPM_MFD_TOUCH_L35_REG, &rb);
	if (!ret && rb != SEC_TS_L35_ON_VAL)
		ret = -EIO;
	if (ret) {
		dev_err(dev, "power: LDO35 not on before LDO43 (%d, 0x6c=%#04x)\n",
			ret, rb);
		goto fail;
	}
	rb = 0;
	ret = sec_ts_rail_update(ACPM_MFD_TOUCH_L43_REG, ACPM_MFD_TOUCH_L43_ON);
	if (!ret)
		ret = sec_ts_rail_read(ACPM_MFD_TOUCH_L43_REG, &rb);
	if (!ret && rb != SEC_TS_L43_ON_VAL)
		ret = -EIO;
	dev_info(dev, "power: LDO43 tsp_avdd on: %d, 0x74=%#04x\n", ret, rb);
	if (ret)
		goto fail;
	mutex_unlock(&sec_ts_power_lock);

	msleep(70);		/* 4.9 sec_ts_start_device() */
	return 0;

fail:
	mutex_unlock(&sec_ts_power_lock);
	sec_ts_power_off(ts, "power-on failed");
	return ret;
unlock:
	mutex_unlock(&sec_ts_power_lock);
	return ret;
}

static int sec_ts_rails_now(u8 *l35, u8 *l43)
{
	return sec_ts_rails_read(l35, l43);
}

/*
 * 4.9 sec_ts_wait_for_ready(SEC_TS_ACK_BOOT_COMPLETE): while the IRQ line
 * is low, pop events until the boot-complete status event, 20 ms apart.
 * Read-only (READ_ONE_EVENT); a timeout is logged and probe goes on.
 */
static void sec_ts_wait_for_ready(struct sec_ts *ts)
{
	u8 ev[SEC_TS_EVENT_BUFF_SIZE] = { 0 };
	unsigned int stype;
	int retry;

	for (retry = 0; retry <= SEC_TS_WAIT_RETRY; retry++) {
		if (!gpiod_get_raw_value_cansleep(ts->irq_gpio) &&
		    !sec_ts_read(ts, SEC_TS_READ_ONE_EVENT, ev, sizeof(ev))) {
			stype = (ev[0] >> 2) & 0xf;
			if ((stype == TYPE_STATUS_EVENT_INFO ||
			     stype == TYPE_STATUS_EVENT_VENDOR_INFO) &&
			    ev[1] == SEC_TS_ACK_BOOT_COMPLETE) {
				dev_info(&ts->client->dev,
					 "boot complete after %d polls: %8ph\n",
					 retry, ev);
				return;
			}
		}
		msleep(20);
	}
	dev_warn(&ts->client->dev, "no boot-complete event in %d ms (last %8ph)\n",
		 SEC_TS_WAIT_RETRY * 20, ev);
}

/*
 * DT samsung,acpm-touch-power: power the IC before identifying it. Returns
 * -EPROBE_DEFER until the S2MPS18 driver has sealed the ACPM write policy;
 * any other failure leaves the IC unpowered and probe reports "absent".
 */
static int sec_ts_power_up(struct sec_ts *ts)
{
	struct device *dev = &ts->client->dev;
	int policy = exynos_acpm_mfd_touch_rails_policy();

	if (policy == -EAGAIN)
		return dev_err_probe(dev, -EPROBE_DEFER,
				     "waiting for the S2MPS18 ACPM write policy\n");
	if (policy != 1) {
		dev_err(dev, "power: ACPM policy refuses touch rails (%d; S2MPS18 node needs samsung,touch-rail-update), not powering\n",
			policy);
		return -EPERM;
	}
	ts->power_err = sec_ts_power_on(ts);
	if (ts->power_err)
		return ts->power_err;
	sec_ts_wait_for_ready(ts);
	return 0;
}
#else
/*
 * Module build or no ACPM: no power path at all (the exynos_acpm_*
 * accessors are not exported), so the DT property only logs.
 */
static void sec_ts_power_off(struct sec_ts *ts, const char *why)
{
}

static int sec_ts_rails_now(u8 *l35, u8 *l43)
{
	return -EOPNOTSUPP;
}

static int sec_ts_power_up(struct sec_ts *ts)
{
	dev_err(&ts->client->dev,
		"power: samsung,acpm-touch-power needs a built-in driver and CONFIG_EXYNOS_ACPM, not powering\n");
	ts->power_err = -EOPNOTSUPP;
	return -EOPNOTSUPP;
}
#endif

static int sec_ts_identify(struct sec_ts *ts)
{
	struct device *dev = &ts->client->dev;
	u8 integrity = 0, boot = 0, status[4] = { 0 };
	int ret;

	ret = sec_ts_read(ts, SEC_TS_READ_DEVICE_ID, ts->device_id, 5);
	if (ret) {
		dev_err(dev,
			"no answer at %#04x (%d): IC not powered? Needs S2MPS18 LDO35 1.8 V (tsp_io) then LDO43 3.0 V (tsp_avdd); power control %s, stopping\n",
			ts->client->addr, ret,
			!ts->power_ctl ? "off (no samsung,acpm-touch-power)" :
			ts->powered ? "on, rails on" : "on, rails NOT on");
		ts->state = SEC_TS_ABSENT;
		return -ENODEV;
	}
	dev_info(dev, "device id %5ph\n", ts->device_id);
	if (!memchr_inv(ts->device_id, 0, 5) || !memchr_inv(ts->device_id, 0xff, 5)) {
		dev_err(dev, "implausible device id, stopping\n");
		ts->state = SEC_TS_REFUSED;
		return -ENODEV;
	}

	ret = sec_ts_read(ts, SEC_TS_READ_FIRMWARE_INTEGRITY, &integrity, 1);
	if (!ret)
		ret = sec_ts_read(ts, SEC_TS_READ_BOOT_STATUS, &boot, 1);
	if (!ret)
		ret = sec_ts_read(ts, SEC_TS_READ_TS_STATUS, status, 4);
	if (!ret)
		ret = sec_ts_read_versions(ts);
	if (ret) {
		dev_err(dev, "status/version read failed: %d\n", ret);
		ts->state = SEC_TS_FAILED;
		return ret;
	}
	dev_info(dev, "integrity %#04x boot %#04x status %4ph\n", integrity, boot, status);
	dev_info(dev, "chip %s, image %4ph core %4ph config %4ph\n",
		 sec_ts_family(ts->img_ver[0]), ts->img_ver, ts->core_ver, ts->para_ver);

	/*
	 * 4.9 sec_ts.c:2414-2456 forces a firmware flash in these cases.
	 * Stage 1 never flashes: refuse and leave the IC alone.
	 */
	if (!(integrity & 0x80) || boot != SEC_TS_STATUS_APP_MODE ||
	    status[1] == TOUCH_SYSTEM_MODE_FLASH) {
		dev_err(dev,
			"IC firmware not in application mode (4.9 would re-flash here); not touching it\n");
		ts->state = SEC_TS_REFUSED;
		return -ENODEV;
	}
	return 0;
}

static int sec_ts_start(struct sec_ts *ts)
{
	struct device *dev = &ts->client->dev;
	u8 info[11] = { 0 }, id[3] = { 0 };
	int ret;

	sec_ts_drain_pending(ts);

	/* 4.9 sec_ts_read_information(), sec_ts.c:2055-2140 */
	ret = sec_ts_read(ts, SEC_TS_READ_ID, id, 3);
	if (!ret)
		ret = sec_ts_read(ts, SEC_TS_READ_PANEL_INFO, info, 11);
	if (!ret)
		ret = sec_ts_read(ts, SEC_TS_CMD_SET_TOUCHFUNCTION, ts->touch_func, 2);
	if (ret) {
		dev_err(dev, "information read failed: %d\n", ret);
		return ret;
	}
	ts->max_x = (info[0] << 8) | info[1];
	ts->max_y = (info[2] << 8) | info[3];
	ts->tx_count = info[8];
	ts->rx_count = info[9];
	dev_info(dev, "id %3ph, panel %ux%u display %ux%u tx %u rx %u, functions %2ph\n",
		 id, ts->max_x, ts->max_y, (info[4] << 8) | info[5],
		 (info[6] << 8) | info[7], ts->tx_count, ts->rx_count, ts->touch_func);

	/* 4.9 sec_ts.c:2469-2470 */
	if ((ts->touch_func[0] & SEC_TS_DEFAULT_SETFUNC) != SEC_TS_DEFAULT_SETFUNC) {
		ts->touch_func[0] |= SEC_TS_DEFAULT_SETFUNC;
		ret = sec_ts_write(ts, SEC_TS_CMD_SET_TOUCHFUNCTION, ts->touch_func, 2);
		if (ret)
			dev_err(dev, "SET_TOUCHFUNCTION failed: %d\n", ret);
	} else {
		dev_info(dev, "touch functions already enabled, not written\n");
	}

	/* 4.9 sec_ts.c:2483-2484 */
	ret = sec_ts_write(ts, SEC_TS_CMD_SENSE_ON, NULL, 0);
	if (ret)
		dev_err(dev, "SENSE_ON failed: %d\n", ret);
	return ret;
}

static int sec_ts_input_init(struct sec_ts *ts)
{
	struct device *dev = &ts->client->dev;
	struct input_dev *input;
	u32 dx = 1440, dy = 2960;
	int ret;

	input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;

	/* 4.9 sec_ts_set_input_prop() */
	input->name = SEC_TS_INPUT_NAME;
	input->phys = SEC_TS_INPUT_NAME "/input1";
	input->id.bustype = BUS_I2C;

	/* Axis range from the IC (4.9 behaviour), DT size as fallback. */
	device_property_read_u32(dev, "touchscreen-size-x", &dx);
	device_property_read_u32(dev, "touchscreen-size-y", &dy);
	if (ts->max_x && ts->max_y) {
		if (ts->max_x != dx || ts->max_y != dy)
			dev_warn(dev, "IC reports %ux%u, DT says %ux%u: using the IC's\n",
				 ts->max_x, ts->max_y, dx, dy);
		dx = ts->max_x;
		dy = ts->max_y;
	}
	input_set_abs_params(input, ABS_MT_POSITION_X, 0, dx - 1, 0, 0);
	input_set_abs_params(input, ABS_MT_POSITION_Y, 0, dy - 1, 0, 0);
	input_set_abs_params(input, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);
	input_set_abs_params(input, ABS_MT_TOUCH_MINOR, 0, 255, 0, 0);
	input_set_capability(input, EV_KEY, BTN_TOOL_FINGER);
	if (ts->hw6) {
		/* 4.9 sec_ts_set_input_prop(): the gesture keys */
		input_set_capability(input, EV_KEY, KEY_POWER);
		input_set_capability(input, EV_KEY, SEC_TS_KEY_BLACK_UI_GESTURE);
		if (ts->force_key)
			input_set_capability(input, EV_KEY, KEY_HOMEPAGE);
	}

	ret = input_mt_init_slots(input, SEC_TS_MAX_TOUCH, INPUT_MT_DIRECT);
	if (ret)
		return ret;

	ts->input = input;
	input_set_drvdata(input, ts);
	ret = input_register_device(input);
	if (ret)
		return ret;
	dev_info(dev, "input %s, %ux%u, %d slots\n", input->name, dx, dy,
		 SEC_TS_MAX_TOUCH);
	return 0;
}

static void sec_ts_selftest_work(struct work_struct *work)
{
	struct sec_ts *ts = container_of(to_delayed_work(work), struct sec_ts,
					 selftest_work);
	u8 id[5] = { 0 }, img[4] = { 0 }, boot = 0, status[4] = { 0 };
	int ret = -ENODEV, line = -1;
	bool pass;

	mutex_lock(&ts->event_lock);
	pr_info("touch selftest: start uptime=%u ms state=%s addr=%#04x\n",
		jiffies_to_msecs(jiffies - INITIAL_JIFFIES),
		sec_ts_state_names[ts->state], ts->client->addr);

	if (ts->power_ctl && !ts->powered) {
		pr_info("touch selftest: IC rails off (power-on refused/failed or probe failure), no IC reads\n");
	} else if (ts->state != SEC_TS_ABSENT) {
		ret = sec_ts_read(ts, SEC_TS_READ_DEVICE_ID, id, 5);
		pr_info("touch selftest: chip id %5ph (probe %5ph) %s\n", id,
			ts->device_id, ret ? "READ FAILED" :
			memcmp(id, ts->device_id, 5) ? "CHANGED" : "stable");
		if (!ret)
			ret = sec_ts_read(ts, SEC_TS_READ_IMG_VERSION, img, 4);
		if (!ret)
			ret = sec_ts_read(ts, SEC_TS_READ_BOOT_STATUS, &boot, 1);
		if (!ret)
			ret = sec_ts_read(ts, SEC_TS_READ_TS_STATUS, status, 4);
		pr_info("touch selftest: chip %s fw image %4ph core %4ph config %4ph (now %4ph) boot %#04x status %4ph\n",
			sec_ts_family(ts->img_ver[0]), ts->img_ver, ts->core_ver,
			ts->para_ver, img, boot, status);
	} else {
		pr_info("touch selftest: IC did not answer at probe (unpowered?): LDO35 tsp_io 1.8 V + LDO43 tsp_avdd 3.0 V needed, see pmic selftest L35CTRL(0x6c)/L43CTRL(0x74)\n");
	}
	if (ts->power_ctl) {
		u8 l35 = 0, l43 = 0;
		int r = sec_ts_rails_now(&l35, &l43);

		pr_info("touch selftest: power control on, power-on result %d, rails %s, now 0x6c=%#04x 0x74=%#04x (read %d)\n",
			ts->power_err, ts->powered ? "on" : "off", l35, l43, r);
	} else {
		pr_info("touch selftest: power control off (no samsung,acpm-touch-power)\n");
	}
	if (ts->irq_gpio)
		line = gpiod_get_raw_value_cansleep(ts->irq_gpio);

	pr_info("touch selftest: events since boot: press=%u move=%u release=%u status=%u gesture=%u irqs=%u idle_irqs=%u overflows=%u ic_resets=%u\n",
		ts->press, ts->move, ts->release, ts->status_events,
		ts->gesture_events, ts->irqs, ts->idle_irqs, ts->overflows,
		ts->ic_resets);
	pr_info("touch selftest: irq line=%d (%s) irq %s, fingers down=%u, i2c errors=%u\n",
		line, line == 0 ? "asserted" : line == 1 ? "idle" : "n/a",
		ts->irq_disabled ? "DISABLED (storm guard)" : "enabled",
		(unsigned int)hweight_long(ts->active), ts->i2c_errors);
	pr_info("touch selftest: IC writes: SENSE_ON(0x10)=%u SET_TOUCHFUNCTION(0x30)=%u, refused=%u; no firmware/flash/NVM/calibration code built\n",
		ts->writes_sense_on, ts->writes_touchfunc, ts->refused);
	if (ts->hw6)
		pr_info("touch selftest: hw6 low power %s: sponge %s, flags %#04x, %s; entries %u exits %u syncs %u errors %u, wake %s (0x60c bit %d, errors %u); suspends refused %u, fallbacks %u; storm trips %u recoveries %u; gestures spay %u aod-tap %u single-tap %u KEY_POWER %u force %u; LP/sponge writes %u\n",
			READ_ONCE(ts->hw6_lp) ? "available" : "NOT available (no screen notifier)",
			ts->use_sponge ? "yes" : "no", READ_ONCE(ts->lp_mode),
			READ_ONCE(ts->lp_active) ? "IC in low power now" : "IC not in low power",
			ts->lp_entries, ts->lp_exits, ts->lp_syncs, ts->lp_errs,
			ts->wake_on ? "armed" : "off", ts->wake_bit, ts->wake_errs,
			ts->susp_refusals, ts->fallbacks, ts->storm_trips, ts->storm_recoveries,
			ts->g_spay, ts->g_aod, ts->g_single, ts->g_power, ts->g_force,
			ts->writes_lp);

	pass = ts->state == SEC_TS_RUNNING && !ret && !ts->irq_disabled &&
	       !ts->refused;
	pr_info("touch selftest: %s%s\n", pass ? "PASS" : "FAIL",
		pass && !ts->press ? " (driver up; no touch seen yet)" : "");
	mutex_unlock(&ts->event_lock);
}

static void sec_ts_cancel_selftest(void *data)
{
	struct sec_ts *ts = data;

	cancel_delayed_work_sync(&ts->selftest_work);
}

static int sec_ts_display_event(struct notifier_block *nb, unsigned long ev, void *data);
static void sec_ts_screen_work(struct work_struct *work);
static void sec_ts_display_unhook(void *data);

/* ---------------------------------------------------------------- hw6 */

/*
 * The sponge library (4.9 SEC_TS_SUPPORT_SPONGELIB): parameters in IC RAM
 * written as SPONGE_WRITE_PARAM <offset u16 LE> <value>, then
 * SPONGE_NOTIFY_PACKET. Volatile (an IC reset clears them).
 */

/* 4.9 sec_ts_set_custom_library(): the flags at offset 0 */
static int sec_ts_sponge_mode(struct sec_ts *ts, u8 mode)
{
	u8 d[3] = { SEC_TS_SPONGE_OFF_MODE, 0, mode };
	int ret, r2;

	ret = sec_ts_write(ts, SEC_TS_CMD_SPONGE_WRITE_PARAM, d, sizeof(d));
	r2 = sec_ts_write(ts, SEC_TS_CMD_SPONGE_NOTIFY_PACKET, NULL, 0);	/* 4.9 sends it either way */
	return ret ?: r2;
}

/* 4.9 set_aod_rect / sec_ts_set_default_aod_rect(): w, h, x, y at offset 2 */
static int sec_ts_sponge_rect(struct sec_ts *ts, const int rect[4])
{
	u8 d[10] = { SEC_TS_SPONGE_OFF_AOD_RECT, 0 };
	int i, ret;

	for (i = 0; i < 4; i++) {
		d[i * 2 + 2] = rect[i] & 0xff;
		d[i * 2 + 3] = (rect[i] >> 8) & 0xff;
	}
	ret = sec_ts_write(ts, SEC_TS_CMD_SPONGE_WRITE_PARAM, d, sizeof(d));
	if (!ret)
		ret = sec_ts_write(ts, SEC_TS_CMD_SPONGE_NOTIFY_PACKET, NULL, 0);
	return ret;
}

/* 4.9 sec_ts_input_close(): the time for the library's AOD clock (offset 0x10) */
static int sec_ts_sponge_utc(struct sec_ts *ts)
{
	u32 t = (u32)ktime_get_real_seconds();
	u8 d[6] = { SEC_TS_SPONGE_OFF_UTC, 0, t & 0xff, (t >> 8) & 0xff,
		    (t >> 16) & 0xff, (t >> 24) & 0xff };
	int ret;

	ret = sec_ts_write(ts, SEC_TS_CMD_SPONGE_WRITE_PARAM, d, sizeof(d));
	if (!ret)
		ret = sec_ts_write(ts, SEC_TS_CMD_SPONGE_NOTIFY_PACKET, NULL, 0);
	return ret;
}

/*
 * 4.9 sec_ts_read_from_sponge() for get_aod_rect: SPONGE_READ_PARAM with
 * the address (offset 2), then the read. 4.9 disables the IRQ around it;
 * here the three transfers run under one i2c_lock, so no event read can
 * come in between.
 */
static int sec_ts_sponge_read_rect(struct sec_ts *ts, u8 *out)
{
	static const u8 addr[2] = { SEC_TS_SPONGE_OFF_AOD_RECT, 0 };
	struct i2c_msg wa = { .addr = ts->client->addr, .len = 3, .buf = ts->wbuf };
	struct i2c_msg wr = { .addr = ts->client->addr, .len = 1, .buf = &ts->cmd };
	struct i2c_msg rd = { .addr = ts->client->addr, .flags = I2C_M_RD, .len = 8,
			      .buf = ts->buf };
	int retry, ret = -EIO;

	if (!sec_ts_write_allowed(ts, SEC_TS_CMD_SPONGE_READ_PARAM, addr, 2) ||
	    !sec_ts_read_allowed(ts, SEC_TS_CMD_SPONGE_READ_PARAM, 8)) {
		ts->refused++;
		return -EPERM;
	}
	mutex_lock(&ts->i2c_lock);
	for (retry = 0; retry < SEC_TS_I2C_RETRY; retry++) {
		ts->wbuf[0] = SEC_TS_CMD_SPONGE_READ_PARAM;
		memcpy(&ts->wbuf[1], addr, 2);
		ts->cmd = SEC_TS_CMD_SPONGE_READ_PARAM;
		ret = sec_ts_xfer_one(ts, &wa);
		if (!ret)
			ret = sec_ts_xfer_one(ts, &wr);
		if (!ret)
			ret = sec_ts_xfer_one(ts, &rd);
		if (!ret)
			break;
		usleep_range(1000, 1100);
	}
	if (!ret)
		memcpy(out, ts->buf, 8);
	else
		ts->i2c_errors++;
	mutex_unlock(&ts->i2c_lock);
	return ret;
}

/*
 * 4.9 sec_ts_set_lowpowermode(): SET_POWER_MODE, 50 ms, read back, up to
 * five writes. 4.9 then goes on even after five mismatches; here a
 * mismatch is a failure (retried by the screen work).
 */
static int sec_ts_power_mode(struct sec_ts *ts, u8 mode)
{
	u8 rd = 0xff;
	int i, ret = -EIO;

	for (i = 0; i < SEC_TS_PMODE_TRIES; i++) {
		ret = sec_ts_write(ts, SEC_TS_CMD_SET_POWER_MODE, &mode, 1);
		if (ret)
			return ret;
		msleep(SEC_TS_PMODE_WAIT_MS);
		ret = sec_ts_read(ts, SEC_TS_CMD_SET_POWER_MODE, &rd, 1);
		if (ret)
			return ret;
		if (rd == mode)
			return 0;
		ret = -EIO;
	}
	dev_err(&ts->client->dev, "power mode %u not taken (reads %u)\n", mode, rd);
	return ret;
}

/*
 * screen_lock held: the wanted state of the model (r1 S1-S4, S6). The
 * wanted flags are 0 without a usable library (no low power then).
 */
static void sec_ts_tlp_state(struct sec_ts *ts, struct e9810_tlp_state *st)
{
	lockdep_assert_held(&ts->screen_lock);
	memset(st, 0, sizeof(*st));
	st->want_off = ts->want_off;
	st->pm_suspended = ts->pm_suspended;
	st->want_flags = READ_ONCE(ts->hw6_lp) && ts->use_sponge ?
			 ts->lp_mode & E9810_LP_FLAGS : 0;
	st->fallback = ts->lp_fallback;
	st->ic_off = ts->sense_off;
	st->irq_off = ts->scr_irq_off;
	st->storm = READ_ONCE(ts->irq_disabled) && READ_ONCE(ts->hw6_lp);
	st->ic_lp = ts->lp_ic;
	st->lp_ok = ts->lp_ok;
	st->ic_flags = ts->ic_flags;
	st->aod_want = e9810_lp_aod_want(st->want_flags, ts->rect);
	st->aod_ic = ts->aod_ic;
	st->rect_dirty = ts->rect_dirty;
	st->may_wake = device_may_wakeup(&ts->client->dev);
	st->wake_on = ts->wake_on;
}

/*
 * The 4.9 low-power entry (sec_ts_input_close() + sec_ts_set_lowpowermode
 * (TO_LOWPOWER_MODE)), screen_lock held, IRQ off, IC sensing (a low power
 * is always left first): UTC, the sponge flags, WAKEUP_GESTURE_MODE,
 * LPM_AOD_OFF_ON (the wanted 0x9B), SET_POWER_MODE 1 read back,
 * CLEAR_EVENT_STACK (older events, a stale reset event too, are gone), the
 * AOD rect with AOD wanted (r1 S4: part of every entry, also after an IC
 * reset nobody saw while sensing was off; its failure fails the entry),
 * every finger released. The commands change the configuration only under
 * screen_lock too (r1 S1), so it is one consistent snapshot; ic_flags /
 * aod_ic record what the IC got. lp_ic is set first: from here on the IC may
 * be in low power until a verified exit.
 */
static int sec_ts_lp_enter(struct sec_ts *ts, const struct e9810_tlp_state *st)
{
	u8 mode = st->want_flags, b;
	int ret;

	ts->lp_ic = true;
	ts->lp_ok = false;
	ts->aod_ic = -1;
	WRITE_ONCE(ts->lp_active, false);
	if (sec_ts_sponge_utc(ts))
		dev_warn(&ts->client->dev, "low power: UTC to the sponge library failed\n");
	ret = sec_ts_sponge_mode(ts, mode);
	if (ret)
		return ret;
	b = e9810_lp_gesture_byte(mode);
	ret = sec_ts_write(ts, SEC_TS_CMD_WAKEUP_GESTURE_MODE, &b, 1);
	if (ret)
		return ret;
	b = st->aod_want;
	ret = sec_ts_write(ts, SEC_TS_CMD_LPM_AOD_OFF_ON, &b, 1);
	if (ret)
		return ret;
	ret = sec_ts_power_mode(ts, 1);
	if (ret)
		return ret;
	ret = sec_ts_write(ts, SEC_TS_CMD_CLEAR_EVENT_STACK, NULL, 0);
	if (ret)
		return ret;
	if (mode & E9810_LP_AOD) {
		ret = sec_ts_sponge_rect(ts, ts->rect);
		if (ret) {
			dev_warn(&ts->client->dev, "low power: AOD rect not written (%d): entry retried\n", ret);
			return ret;
		}
		ts->rect_dirty = false;
	}
	mutex_lock(&ts->event_lock);
	sec_ts_release_all(ts);
	mutex_unlock(&ts->event_lock);
	ts->ic_flags = mode;
	ts->aod_ic = st->aod_want;
	ts->lp_ok = true;
	WRITE_ONCE(ts->lp_active, true);
	WRITE_ONCE(ts->lp_drop_coords, false);
	ts->lp_entries++;
	return 0;
}

/*
 * r1 S1/S4, screen_lock held, in a current low power: the AOD rect (dirty,
 * with AOD wanted) and 0x9B made equal to the wanted ones (4.9 set_aod_rect
 * in LPM). A failure is retried by the screen work.
 */
static int sec_ts_lp_sync(struct sec_ts *ts, const struct e9810_tlp_state *st)
{
	u8 b;
	int ret;

	if (ts->rect_dirty && (st->want_flags & E9810_LP_AOD)) {
		ret = sec_ts_sponge_rect(ts, ts->rect);
		if (ret)
			return ret;
		ts->rect_dirty = false;
	}
	if (ts->aod_ic != st->aod_want) {
		b = st->aod_want;
		ret = sec_ts_write(ts, SEC_TS_CMD_LPM_AOD_OFF_ON, &b, 1);
		ts->aod_ic = ret ? -1 : st->aod_want;
		if (ret)
			return ret;
	}
	ts->lp_syncs++;
	return 0;
}

/*
 * 4.9 sec_ts_set_lowpowermode(TO_TOUCH_MODE): SET_POWER_MODE 0 read back.
 * lp_ok is cleared first (touch-lp model): from the first write the IC may
 * have left the entry's settings even if the read back fails.
 */
static int sec_ts_lp_exit(struct sec_ts *ts)
{
	int ret;

	ts->lp_ok = false;
	WRITE_ONCE(ts->lp_active, false);
	ret = sec_ts_power_mode(ts, 0);
	if (ret)
		return ret;
	mutex_lock(&ts->event_lock);
	sec_ts_release_all(ts);
	mutex_unlock(&ts->event_lock);
	ts->lp_ic = false;
	ts->lp_exits++;
	return 0;
}

/*
 * The touch IRQ as a wake source in low power (4.9: enable_irq_wake() when
 * device_may_wakeup()), and its PMU 0x60c bit required by sleep-1's deep
 * sleep check while armed. screen_lock held. r1 S3: wake_on means armed;
 * the policy (device_may_wakeup(), storm mask) is evaluated by the plan at
 * every apply (every suspend too), which arms or disarms to match.
 */
static int sec_ts_wake(struct sec_ts *ts, bool on)
{
	struct device *dev = &ts->client->dev;
	int ret, bit;

	if (!on) {
		if (!ts->wake_on)
			return 0;
		if (ts->wake_bit >= 0)
			exynos9810_sleep_wake_require(ts->client->irq, false);
		disable_irq_wake(ts->client->irq);
		ts->wake_bit = -1;
		ts->wake_on = false;
		return 0;
	}
	if (ts->wake_on)
		return 0;
	ret = enable_irq_wake(ts->client->irq);
	if (ret) {
		ts->wake_errs++;
		return ret;
	}
	bit = exynos9810_sleep_wake_require(ts->client->irq, true);
	if (bit < 0 && bit != -ENODEV)
		dev_warn_once(dev, "low power: no PMU 0x60c bit for IRQ %d (%d): deep sleep does not require it\n",
			      ts->client->irq, bit);
	ts->wake_bit = bit;
	ts->wake_on = true;
	return 0;
}

/* a mode request (command, gesture flags): the screen work applies it now */
static void sec_ts_lp_kick(struct sec_ts *ts)
{
	if (READ_ONCE(ts->hw6_lp) && !READ_ONCE(ts->screen_dead))
		mod_delayed_work(system_freezable_wq, &ts->screen_work, 0);
}

/*
 * Probe, IC running, hw6: 4.9 sec_ts_check_custom_library() (the library
 * name must start with the model, DT samsung,touch-model-name = 4.9
 * sec,project_name[1]) and sec_ts_set_custom_library() with the probe
 * flags (4.9: FORCE_KEY with a pressure sensor).
 */
static void sec_ts_hw6_probe(struct sec_ts *ts)
{
	struct device *dev = &ts->client->dev;
	const char *model = NULL;
	u32 mc[2] = { 4096, 4096 };
	int ret;

	ts->wake_bit = -1;
	ts->aod_ic = -1;
	ts->rect_dirty = true;		/* the IC's rect is not known: written at the first AOD entry */
	ts->force_key = device_property_read_bool(dev, "samsung,touch-lp-force-key");
	device_property_read_string(dev, "samsung,touch-model-name", &model);
	device_property_read_u32_array(dev, "samsung,touch-max-coords", mc, 2);
	ts->coord_max_x = clamp_val(mc[0], 1, 65536) - 1;	/* 4.9 sec,max_coords - 1 */
	ts->coord_max_y = clamp_val(mc[1], 1, 65536) - 1;
	ret = sec_ts_read(ts, SEC_TS_CMD_SPONGE_GET_INFO, ts->sponge_info,
			  SEC_TS_SPONGE_INFO_LEN);
	ts->use_sponge = !ret && model && strlen(model) >= 4 &&
			 !memcmp(ts->sponge_info, model, 4);
	dev_info(dev, "hw6: sponge library %*ph (%d), model %s: %s\n",
		 SEC_TS_SPONGE_INFO_LEN, ts->sponge_info, ret, model ?: "(none)",
		 ts->use_sponge ? "SPONGE" : "VENDOR (no gestures)");
	if (ts->force_key)
		ts->lp_mode |= E9810_LP_FORCE_KEY;	/* 4.9 support_pressure */
	if (ts->use_sponge && sec_ts_sponge_mode(ts, ts->lp_mode))
		dev_warn(dev, "hw6: sponge flags at probe not written\n");
}

/* ---------------------------------------------------------------- hw2 */

/*
 * 4.9 sec_ts_reinit() order after a power-on / IC reset: cover type (when a
 * cover is set), touch functions (default bits + glove/cover), S Pen mode
 * (when not global), brush, touchable area, charger mode (when not "no
 * charger"). Every value is volatile in the IC.
 */
/*
 * @ic_reset: the IC confirmed a reset (BOOT_COMPLETE): it is back in global
 * pen scan. Otherwise (screen on, retry) the pen mode is written whatever
 * it is (Sol S2). Returns 0 when every write went out, else an error: the
 * caller retries (int12 r1, Sol S1).
 */
static int sec_ts_reapply_modes(struct sec_ts *ts, bool ic_reset)
{
	int ret = 0, r;

	mutex_lock(&ts->mode_lock);
	if (!ts->hw2_live) {
		/* removal in progress: the base re-send only */
		mutex_unlock(&ts->mode_lock);
		return sec_ts_write(ts, SEC_TS_CMD_SET_TOUCHFUNCTION, ts->touch_func, 2);
	}
	if (ts->flip_enable) {
		ret |= sec_ts_write(ts, SEC_TS_CMD_SET_COVERTYPE, &ts->cover_cmd, 1);
		ts->touch_func[0] |= SEC_TS_BIT_SETFUNC_COVER;
	} else {
		ts->touch_func[0] &= ~SEC_TS_BIT_SETFUNC_COVER;
	}
	if (ts->glove)
		ts->touch_func[0] |= SEC_TS_BIT_SETFUNC_GLOVE;
	else
		ts->touch_func[0] &= ~SEC_TS_BIT_SETFUNC_GLOVE;
	ts->touch_func[0] |= SEC_TS_DEFAULT_SETFUNC;
	ret |= sec_ts_write(ts, SEC_TS_CMD_SET_TOUCHFUNCTION, ts->touch_func, 2);
	ts->spen_valid = false;
	if (ts->spen_mode != CROWNLTE_SPEN_GLOBAL_SCAN || !ic_reset) {
		/*
		 * int12 r1 (Sol S2): outside a confirmed IC reset the IC may
		 * still hold an older scan mode (e.g. a failed switch to global
		 * left spen_mode GLOBAL with spen_valid false): write it, and
		 * mark it valid only when the write went out.
		 */
		r = sec_ts_write(ts, SEC_TS_CMD_SET_SPENMODE, &ts->spen_mode, 1);
		ts->spen_valid = !r;
		ret |= r;
	} else {
		ts->spen_valid = true;	/* the IC resets to global scan */
	}
	/* not in 4.9 sec_ts_reinit(): an IC reset would silently drop it */
	if (ts->dead_zone_set)
		ret |= sec_ts_write(ts, SEC_TS_CMD_EDGE_DEADZONE, &ts->dead_zone, 1);
	if (ts->brush_mode)
		ret |= sec_ts_write(ts, SEC_TS_CMD_SET_BRUSH_MODE, &ts->brush_mode, 1);
	if (ts->touchable_area)
		ret |= sec_ts_write(ts, SEC_TS_CMD_SET_TOUCHABLE_AREA, &ts->touchable_area, 1);
	if (ts->charger_mode != SEC_TS_CHARGER_MODE_NO)
		ret |= sec_ts_write(ts, SET_TS_CMD_SET_CHARGER_MODE, &ts->charger_mode, 1);
	/*
	 * A hook request that raced the reset is applied now. Queued under
	 * mode_lock while live (Sol R2-S3): the cleanup clears hw2_live under
	 * the same lock before its final cancel_work_sync().
	 */
	queue_work(system_highpri_wq, &ts->spen_work);
	mutex_unlock(&ts->mode_lock);
	if (ret)
		dev_err(&ts->client->dev, "re-sending the runtime modes failed\n");
	return ret ? -EIO : 0;
}

/* ---- S Pen hook (4.9 set_spen_mode()) ---- */

static DEFINE_SPINLOCK(sec_ts_spen_lock);
static struct sec_ts *sec_ts_spen_ts;		/* NULL until the IC runs */
static u8 sec_ts_spen_req = CROWNLTE_SPEN_GLOBAL_SCAN;

/* Any context, either probe order: the write happens in the touch work. */
void crownlte_touch_spen_mode(u8 mode)
{
	unsigned long flags;

	if (mode > CROWNLTE_SPEN_HIGH_NOISE)
		return;
	spin_lock_irqsave(&sec_ts_spen_lock, flags);
	sec_ts_spen_req = mode;
	if (sec_ts_spen_ts)
		queue_work(system_highpri_wq, &sec_ts_spen_ts->spen_work);
	spin_unlock_irqrestore(&sec_ts_spen_lock, flags);
}
EXPORT_SYMBOL_GPL(crownlte_touch_spen_mode);

static void sec_ts_spen_work(struct work_struct *work)
{
	struct sec_ts *ts = container_of(work, struct sec_ts, spen_work);
	unsigned long flags;
	u8 mode;

	spin_lock_irqsave(&sec_ts_spen_lock, flags);
	mode = sec_ts_spen_req;
	spin_unlock_irqrestore(&sec_ts_spen_lock, flags);

	mutex_lock(&ts->mode_lock);
	if (ts->hw2_live && ts->state == SEC_TS_RUNNING &&
	    (!ts->spen_valid || ts->spen_mode != mode)) {
		ts->spen_valid = !sec_ts_write(ts, SEC_TS_CMD_SET_SPENMODE, &mode, 1);
		/* on failure the next request (or IC reset) tries again */
		ts->spen_mode = mode;
	}
	mutex_unlock(&ts->mode_lock);
}

/* ---- 4.9 sec_cmd: /sys/class/sec/tsp/{cmd,cmd_status,cmd_result,cmd_list} ---- */

enum { SEC_CMD_WAITING, SEC_CMD_RUNNING, SEC_CMD_OK, SEC_CMD_FAIL, SEC_CMD_NA };

struct sec_ts_cmd {
	const char *name;
	/* returns the SEC_CMD_* state; @out gets the result text */
	int (*fn)(struct sec_ts *ts, const int *p, int np, char *out, size_t len);
	bool listed;			/* shown in cmd_list */
	/*
	 * 4.9 sec_cmd_set_cmd_exit() at the end of the command: the next
	 * queued command may run at once. Without it (4.9 info reads,
	 * fw_update, run_force_calibration) the command stays running until
	 * cmd_result is read.
	 */
	bool exit;
	bool hw6;			/* only with samsung,hw6-touch-lp */
};

static bool sec_ts_ready(struct sec_ts *ts)
{
	return ts->hw2_live && ts->state == SEC_TS_RUNNING;
}

static int sec_ts_cmd_ok(char *out, size_t len, int ret)
{
	snprintf(out, len, "%s", ret ? "NG" : "OK");
	return ret ? SEC_CMD_FAIL : SEC_CMD_OK;
}

static int sec_ts_c_vendor(struct sec_ts *ts, const int *p, int np, char *out, size_t len)
{
	snprintf(out, len, "SEC");
	return SEC_CMD_OK;
}

static int sec_ts_c_name(struct sec_ts *ts, const int *p, int np, char *out, size_t len)
{
	if (!sec_ts_ready(ts))
		return sec_ts_cmd_ok(out, len, -ENODEV);
	snprintf(out, len, "%s", sec_ts_family(ts->img_ver[0]));
	return SEC_CMD_OK;
}

/* 4.9 "SE%02X%02X%02X": panel revision (not known here: 00), image version */
static int sec_ts_c_fw_ic(struct sec_ts *ts, const int *p, int np, char *out, size_t len)
{
	if (!sec_ts_ready(ts))
		return sec_ts_cmd_ok(out, len, -ENODEV);
	snprintf(out, len, "SE%02X%02X%02X", 0, ts->img_ver[2], ts->img_ver[3]);
	return SEC_CMD_OK;
}

static int sec_ts_c_x_num(struct sec_ts *ts, const int *p, int np, char *out, size_t len)
{
	if (!sec_ts_ready(ts))
		return sec_ts_cmd_ok(out, len, -ENODEV);
	snprintf(out, len, "%d", ts->tx_count);
	return SEC_CMD_OK;
}

static int sec_ts_c_y_num(struct sec_ts *ts, const int *p, int np, char *out, size_t len)
{
	if (!sec_ts_ready(ts))
		return sec_ts_cmd_ok(out, len, -ENODEV);
	snprintf(out, len, "%d", ts->rx_count);
	return SEC_CMD_OK;
}

/* touch function bits (glove, cover): caller holds mode_lock */
static int sec_ts_write_func(struct sec_ts *ts)
{
	ts->touch_func[0] |= SEC_TS_DEFAULT_SETFUNC;
	return sec_ts_write(ts, SEC_TS_CMD_SET_TOUCHFUNCTION, ts->touch_func, 2);
}

/* 4.9 glove_mode -> sec_ts_glove_mode_enables() */
static int sec_ts_c_glove(struct sec_ts *ts, const int *p, int np, char *out, size_t len)
{
	if (np < 1 || p[0] < 0 || p[0] > 1 || !sec_ts_ready(ts))
		return sec_ts_cmd_ok(out, len, -EINVAL);
	ts->glove = p[0];
	if (ts->glove)
		ts->touch_func[0] |= SEC_TS_BIT_SETFUNC_GLOVE;
	else
		ts->touch_func[0] &= ~SEC_TS_BIT_SETFUNC_GLOVE;
	return sec_ts_cmd_ok(out, len, sec_ts_write_func(ts));
}

/* 4.9 clear_cover_mode,<0..3>,<type> -> sec_ts_set_cover_type() */
static int sec_ts_c_cover(struct sec_ts *ts, const int *p, int np, char *out, size_t len)
{
	int ret = 0;

	if (np < 1 || p[0] < 0 || p[0] > 3 || !sec_ts_ready(ts))
		return sec_ts_cmd_ok(out, len, -EINVAL);
	if (p[0] > 1) {
		int type = np > 1 ? p[1] : 0;

		ts->flip_enable = true;
		ts->cover_type = type;
		switch (type) {		/* 4.9 sec_ts_set_cover_type() */
		case 0: case 1: case 3: case 6: case 7: case 8: case 9: case 10: case 100:
			ts->cover_cmd = (u8)type;
			break;
		default:		/* charger cover, "nothing", unknown */
			ts->cover_cmd = 0;
			break;
		}
		ret = sec_ts_write(ts, SEC_TS_CMD_SET_COVERTYPE, &ts->cover_cmd, 1);
		ts->touch_func[0] |= SEC_TS_BIT_SETFUNC_COVER;
	} else {
		ts->flip_enable = false;
		ts->touch_func[0] &= ~SEC_TS_BIT_SETFUNC_COVER;
	}
	if (!ret)
		ret = sec_ts_write_func(ts);
	return sec_ts_cmd_ok(out, len, ret);
}

/* 4.9 dead_zone_enable (edge dead zone) */
static int sec_ts_c_dead_zone(struct sec_ts *ts, const int *p, int np, char *out, size_t len)
{
	u8 v;

	if (np < 1 || p[0] < 0 || p[0] > 1 || !sec_ts_ready(ts))
		return sec_ts_cmd_ok(out, len, -EINVAL);
	v = p[0];
	ts->dead_zone = v;
	ts->dead_zone_set = true;	/* restored after an IC reset, also 0 */
	return sec_ts_cmd_ok(out, len, sec_ts_write(ts, SEC_TS_CMD_EDGE_DEADZONE, &v, 1));
}

/* 4.9 set_wirelesscharger_mode,<0..3> */
static int sec_ts_c_charger(struct sec_ts *ts, const int *p, int np, char *out, size_t len)
{
	u8 m;

	if (np < 1 || p[0] < 0 || p[0] > 3 || !sec_ts_ready(ts))
		return sec_ts_cmd_ok(out, len, -EINVAL);
	m = ts->charger_mode;
	if (p[0] == 0)
		m |= SEC_TS_CHARGER_MODE_NO;
	else
		m &= ~SEC_TS_CHARGER_MODE_NO;
	if (p[0] == 1)
		m |= SEC_TS_CHARGER_MODE_WIRELESS;
	else if (p[0] == 3)
		m |= SEC_TS_CHARGER_MODE_PACK;
	else
		m &= ~(SEC_TS_CHARGER_MODE_WIRELESS | SEC_TS_CHARGER_MODE_PACK);
	ts->charger_mode = m;
	return sec_ts_cmd_ok(out, len, sec_ts_write(ts, SET_TS_CMD_SET_CHARGER_MODE, &m, 1));
}

static int sec_ts_c_brush(struct sec_ts *ts, const int *p, int np, char *out, size_t len)
{
	if (np < 1 || p[0] < 0 || p[0] > 1 || !sec_ts_ready(ts))
		return sec_ts_cmd_ok(out, len, -EINVAL);
	ts->brush_mode = p[0];
	return sec_ts_cmd_ok(out, len, sec_ts_write(ts, SEC_TS_CMD_SET_BRUSH_MODE,
						    &ts->brush_mode, 1));
}

static int sec_ts_c_touchable(struct sec_ts *ts, const int *p, int np, char *out, size_t len)
{
	if (np < 1 || p[0] < 0 || p[0] > 1 || !sec_ts_ready(ts))
		return sec_ts_cmd_ok(out, len, -EINVAL);
	ts->touchable_area = p[0];
	return sec_ts_cmd_ok(out, len, sec_ts_write(ts, SEC_TS_CMD_SET_TOUCHABLE_AREA,
						    &ts->touchable_area, 1));
}

/*
 * hw6: 4.9 spay_enable / aod_enable / singletap_enable. screen_lock and
 * mode_lock held (r1 S1: serialised with the low-power entry). The wanted
 * flags change and the sponge library is told at once (4.9
 * sec_ts_set_custom_library(), its result ignored as 4.9); the screen work
 * then enters, leaves or re-enters the low-power mode until the IC runs
 * exactly these flags (0x91, 0x39, 0x9B). Without the library 4.9 answers
 * OK and changes nothing, except singletap_enable (NG).
 */
static int sec_ts_lp_flag(struct sec_ts *ts, const int *p, int np, u8 flag,
			  bool ng_without_sponge, char *out, size_t len)
{
	u8 mode;

	lockdep_assert_held(&ts->screen_lock);
	if (np < 1 || p[0] < 0 || p[0] > 1 || !sec_ts_ready(ts) ||
	    (ng_without_sponge && !ts->use_sponge))
		return sec_ts_cmd_ok(out, len, -EINVAL);
	if (ts->use_sponge) {
		mode = p[0] ? ts->lp_mode | flag : ts->lp_mode & ~flag;
		WRITE_ONCE(ts->lp_mode, mode);
		/*
		 * r2 (Sol R2-S1): the write below may change (or half-change)
		 * the sponge flags of the current low power: the applied flags
		 * are stale before it, so the screen work exits and re-enters
		 * with the wanted settings, whatever this write returns and
		 * however many commands come first. The write itself stays
		 * immediate, as 4.9 (the HALs see the same OK/NG).
		 */
		e9810_tlp_flags_written(&ts->ic_flags);
		sec_ts_sponge_mode(ts, mode);
		sec_ts_lp_kick(ts);
	}
	dev_info(&ts->client->dev, "low-power flags %#04x\n", ts->lp_mode);
	return sec_ts_cmd_ok(out, len, 0);
}

static int sec_ts_c_spay(struct sec_ts *ts, const int *p, int np, char *out, size_t len)
{
	return sec_ts_lp_flag(ts, p, np, E9810_LP_SPAY, false, out, len);
}

static int sec_ts_c_singletap(struct sec_ts *ts, const int *p, int np, char *out, size_t len)
{
	return sec_ts_lp_flag(ts, p, np, E9810_LP_SINGLE_TAP, true, out, len);
}

/* 4.9 aod_enable: also the default rect (4.9 sec_ts_set_default_aod_rect()) */
static int sec_ts_c_aod(struct sec_ts *ts, const int *p, int np, char *out, size_t len)
{
	int st = sec_ts_lp_flag(ts, p, np, E9810_LP_AOD, false, out, len);

	if (st != SEC_CMD_OK || !p[0])
		return st;
	ts->rect[0] = ts->coord_max_x;
	ts->rect[1] = ts->coord_max_y;
	ts->rect[2] = 0;
	ts->rect[3] = 0;
	if (!ts->use_sponge)
		return st;
	/* r1 S4: a failed write stays dirty: the next entry / sync writes it */
	ts->rect_dirty = !!sec_ts_sponge_rect(ts, ts->rect);
	sec_ts_lp_kick(ts);
	return sec_ts_cmd_ok(out, len, ts->rect_dirty ? -EIO : 0);
}

/*
 * 4.9 set_aod_rect,w,h,x,y: kept, written to the library, and in low
 * power LPM_AOD_OFF_ON (all zero: on->off, else on). screen_lock held (r1
 * S1): no entry runs meanwhile; what failed stays dirty (rect, 0x9B) and the
 * screen work writes it (r1 S4).
 */
static int sec_ts_c_aod_rect(struct sec_ts *ts, const int *p, int np, char *out, size_t len)
{
	int i, ret;
	u8 b;

	lockdep_assert_held(&ts->screen_lock);
	if (!sec_ts_ready(ts))
		return sec_ts_cmd_ok(out, len, -ENODEV);
	for (i = 0; i < 4; i++)
		ts->rect[i] = i < np ? p[i] : 0;
	dev_info(&ts->client->dev, "AOD rect w %d h %d x %d y %d\n",
		 ts->rect[0], ts->rect[1], ts->rect[2], ts->rect[3]);
	if (!ts->use_sponge)
		return sec_ts_cmd_ok(out, len, 0);
	ret = sec_ts_sponge_rect(ts, ts->rect);
	ts->rect_dirty = ret != 0;
	if (!ret && ts->lp_ok) {
		b = e9810_lp_aod_want(ts->lp_mode, ts->rect);
		ret = sec_ts_write(ts, SEC_TS_CMD_LPM_AOD_OFF_ON, &b, 1);
		ts->aod_ic = ret ? -1 : b;
	}
	sec_ts_lp_kick(ts);
	return sec_ts_cmd_ok(out, len, ret);
}

/* 4.9 get_aod_rect: read from the library and logged; the result is OK/NG */
static int sec_ts_c_get_aod_rect(struct sec_ts *ts, const int *p, int np, char *out, size_t len)
{
	u8 d[8] = { 0 };
	int ret = 0;

	if (!sec_ts_ready(ts))
		return sec_ts_cmd_ok(out, len, -ENODEV);
	if (ts->use_sponge)
		ret = sec_ts_sponge_read_rect(ts, d);
	if (!ret)
		dev_info(&ts->client->dev, "AOD rect read: w %u h %u x %u y %u\n",
			 d[1] << 8 | d[0], d[3] << 8 | d[2], d[5] << 8 | d[4], d[7] << 8 | d[6]);
	return sec_ts_cmd_ok(out, len, ret);
}

/* 4.9 set_lowpower_mode: OK for 0/1, no effect (its body is #if 0 in 4.9) */
static int sec_ts_c_lowpower(struct sec_ts *ts, const int *p, int np, char *out, size_t len)
{
	return sec_ts_cmd_ok(out, len, np < 1 || p[0] < 0 || p[0] > 1 ? -EINVAL : 0);
}

/* gate G-TSP-FW: firmware / NVM / calibration-store commands, refused */
static int sec_ts_c_refused(struct sec_ts *ts, const int *p, int np, char *out, size_t len)
{
	snprintf(out, len, "NG");
	return SEC_CMD_FAIL;
}

/* 4.9 not_support_cmd */
static int sec_ts_c_na(struct sec_ts *ts, const int *p, int np, char *out, size_t len)
{
	snprintf(out, len, "NA");
	return SEC_CMD_NA;
}

/* listed, exit: as 4.9 y771 sec_ts_fn.c (exit = calls sec_cmd_set_cmd_exit()) */
static const struct sec_ts_cmd sec_ts_cmds[] = {
	{ "get_chip_vendor", sec_ts_c_vendor, true, false },
	{ "get_chip_name", sec_ts_c_name, true, false },
	{ "get_fw_ver_ic", sec_ts_c_fw_ic, true, false },
	{ "get_x_num", sec_ts_c_x_num, true, false },
	{ "get_y_num", sec_ts_c_y_num, true, false },
	{ "glove_mode", sec_ts_c_glove, true, true },
	{ "clear_cover_mode", sec_ts_c_cover, true, true },
	{ "dead_zone_enable", sec_ts_c_dead_zone, true, true },
	{ "set_wirelesscharger_mode", sec_ts_c_charger, true, true },
	{ "brush_enable", sec_ts_c_brush, true, true },
	{ "set_touchable_area", sec_ts_c_touchable, true, true },
	/* hw6: 4.9 low-power / wake gestures (all call sec_cmd_set_cmd_exit()) */
	{ "set_lowpower_mode", sec_ts_c_lowpower, true, true, true },
	{ "spay_enable", sec_ts_c_spay, true, true, true },
	{ "set_aod_rect", sec_ts_c_aod_rect, true, true, true },
	{ "get_aod_rect", sec_ts_c_get_aod_rect, true, true, true },
	{ "aod_enable", sec_ts_c_aod, true, true, true },
	{ "singletap_enable", sec_ts_c_singletap, true, true, true },
	/* G-TSP-FW (refused): would write the IC flash/NVM */
	{ "fw_update", sec_ts_c_refused, false, false },
	{ "run_force_calibration", sec_ts_c_refused, false, false },
	{ "set_tsp_test_result", sec_ts_c_refused, false, true },
	{ "clear_tsp_test_result", sec_ts_c_refused, false, true },
	{ "increase_disassemble_count", sec_ts_c_refused, false, true },
	{ "set_external_factory", sec_ts_c_refused, false, true },
	{ "set_mis_cal_spec", sec_ts_c_refused, false, true },
	{ "run_force_pressure_calibration", sec_ts_c_refused, false, true },
	{ "set_pressure_user_level", sec_ts_c_refused, false, true },
	{ "not_support_cmd", sec_ts_c_na, true, true },
};

static const char *const sec_ts_cmd_states[] = {
	[SEC_CMD_WAITING] = "WAITING", [SEC_CMD_RUNNING] = "RUNNING",
	[SEC_CMD_OK] = "OK", [SEC_CMD_FAIL] = "FAIL", [SEC_CMD_NA] = "NOT_APPLICABLE",
};

/*
 * 4.9 sec_cmd_set_cmd_exit(), cmd_lock held: the command releases the
 * interface; a queued command becomes the owner and runs from the work.
 */
static void sec_ts_cmd_exit_locked(struct sec_ts *ts)
{
	ts->cmd_running = false;
	ts->cmd_reserved = false;
	if (ts->q_len && !ts->cmd_dead) {
		ts->cmd_running = true;
		ts->cmd_reserved = true;	/* until the work takes the command */
		ts->cmd_state = SEC_CMD_RUNNING;
		queue_work(system_wq, &ts->cmd_work);
	}
}

/* cmd_lock held, a queued command and none executing: take it */
static void sec_ts_cmd_take_locked(struct sec_ts *ts, char *line, size_t len)
{
	strscpy(line, ts->cmd_queue[ts->q_head], len);
	ts->q_head = (ts->q_head + 1) % SEC_TS_CMD_MAX_QUEUE;
	ts->q_len--;
	ts->cmd_executing = true;
	ts->cmd_reserved = false;
}

/*
 * 4.9 sec_cmd_store_function() for a command already taken (executing).
 * Every comma-separated field after the name must be a decimal integer,
 * a final empty one included (Sol R2-S2); otherwise the command fails
 * (NG) before anything is dispatched. Result and state are published, and
 * the command released if it exits, under cmd_lock in one step.
 */
static void sec_ts_cmd_execute(struct sec_ts *ts, char *line)
{
	struct device *dev = &ts->client->dev;
	char work[SEC_TS_CMD_STR_LEN], res[64] = "";
	const struct sec_ts_cmd *c = NULL;
	int param[SEC_TS_CMD_PARAM_NUM] = { 0 }, np = 0, state;
	bool exit_now = true, bad = false;
	char *cur, *tok;
	size_t i;

	strscpy(work, line, sizeof(work));
	cur = work;
	tok = strsep(&cur, ",");
	for (i = 0; i < ARRAY_SIZE(sec_ts_cmds); i++)
		if (!strcmp(tok, sec_ts_cmds[i].name) && (!sec_ts_cmds[i].hw6 || ts->hw6))
			c = &sec_ts_cmds[i];
	while (cur) {
		tok = strsep(&cur, ",");
		if (np >= SEC_TS_CMD_PARAM_NUM || kstrtoint(tok, 10, &param[np])) {
			bad = true;
			break;
		}
		np++;
	}

	if (bad) {
		/* 4.9 returns before the dispatch: no state change, no write */
		snprintf(res, sizeof(res), "NG");
		state = SEC_CMD_FAIL;
		dev_warn(dev, "sec cmd \"%s\": malformed parameter, not run\n", line);
	} else if (!c) {
		state = sec_ts_c_na(ts, param, np, res, sizeof(res));
	} else {
		/*
		 * r1 S1: the hw6 commands change the low-power configuration
		 * under screen_lock, taken before mode_lock as the screen work
		 * does (screen_lock -> mode_lock); they take no event_lock.
		 */
		if (c->hw6)
			mutex_lock(&ts->screen_lock);
		mutex_lock(&ts->mode_lock);
		state = c->fn(ts, param, np, res, sizeof(res));
		mutex_unlock(&ts->mode_lock);
		if (c->hw6)
			mutex_unlock(&ts->screen_lock);
		exit_now = c->exit;
		if (c->fn == sec_ts_c_refused)
			dev_warn(dev, "%s refused (gate G-TSP-FW: no IC flash/NVM writes)\n", line);
	}

	mutex_lock(&ts->cmd_lock);
	/* 4.9: cmd_result = "<command as written>:<result>" */
	snprintf(ts->cmd_result, sizeof(ts->cmd_result), "%s:%s", line, res);
	ts->cmd_state = state;
	ts->cmd_executing = false;
	if (exit_now)
		sec_ts_cmd_exit_locked(ts);
	mutex_unlock(&ts->cmd_lock);
	wake_up_all(&ts->cmd_wq);
}

/* the next queued command after an exit (4.9 cmd_exit_work) */
static void sec_ts_cmd_work(struct work_struct *work)
{
	struct sec_ts *ts = container_of(work, struct sec_ts, cmd_work);
	char line[SEC_TS_CMD_STR_LEN];

	mutex_lock(&ts->cmd_lock);
	if (ts->cmd_dead || !ts->cmd_running || ts->cmd_executing || !ts->q_len) {
		mutex_unlock(&ts->cmd_lock);
		return;
	}
	sec_ts_cmd_take_locked(ts, line, sizeof(line));
	mutex_unlock(&ts->cmd_lock);
	sec_ts_cmd_execute(ts, line);
}

/* 4.9 sec_cmd_store() with USE_SEC_CMD_QUEUE */
static ssize_t cmd_store(struct device *dev, struct device_attribute *attr,
			 const char *buf, size_t count)
{
	struct sec_ts *ts = dev_get_drvdata(dev);
	char line[SEC_TS_CMD_STR_LEN];
	size_t len = count;
	unsigned int slot;

	if (!count || count >= SEC_TS_CMD_STR_LEN)
		return -EINVAL;
	if (buf[len - 1] == '\n')
		len--;

	mutex_lock(&ts->cmd_lock);
	if (ts->cmd_dead) {
		mutex_unlock(&ts->cmd_lock);
		return -ENODEV;
	}
	if (ts->q_len >= SEC_TS_CMD_MAX_QUEUE) {
		/*
		 * 4.9: queue full -> drop the queued commands, -ENOSPC. The
		 * active command keeps its ownership until its own completion
		 * or result read releases it (Sol R3-S2).
		 */
		ts->q_len = 0;
		if (ts->cmd_reserved) {
			/* the reservation was for a discarded command */
			ts->cmd_reserved = false;
			ts->cmd_running = false;
		}
		mutex_unlock(&ts->cmd_lock);
		return -ENOSPC;
	}
	slot = (ts->q_head + ts->q_len) % SEC_TS_CMD_MAX_QUEUE;
	memcpy(ts->cmd_queue[slot], buf, len);
	ts->cmd_queue[slot][len] = '\0';
	ts->q_len++;
	if (ts->cmd_running) {
		/* 4.9: queued, runs when the running command exits */
		mutex_unlock(&ts->cmd_lock);
		return -EBUSY;
	}
	/* owner and executing in one step: no reader can release it meanwhile */
	ts->cmd_running = true;
	ts->cmd_state = SEC_CMD_RUNNING;
	sec_ts_cmd_take_locked(ts, line, sizeof(line));
	mutex_unlock(&ts->cmd_lock);

	sec_ts_cmd_execute(ts, line);
	return count;
}
static DEVICE_ATTR_WO(cmd);

static ssize_t cmd_status_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sec_ts *ts = dev_get_drvdata(dev);
	int st;

	mutex_lock(&ts->cmd_lock);
	st = ts->cmd_state;
	mutex_unlock(&ts->cmd_lock);
	return sysfs_emit(buf, "%s\n", sec_ts_cmd_states[st]);
}
static DEVICE_ATTR_RO(cmd_status);

/*
 * 4.9 sec_cmd_show_result(): WAITING, the result, then
 * sec_cmd_set_cmd_exit(). A dispatch in progress is waited for first
 * (bounded, interruptible), so the result returned is that command's and
 * only that command is released (Sol R2-S1).
 */
static ssize_t cmd_result_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sec_ts *ts = dev_get_drvdata(dev);
	long t;
	ssize_t n;

	mutex_lock(&ts->cmd_lock);
	while (ts->cmd_executing) {
		mutex_unlock(&ts->cmd_lock);
		t = wait_event_interruptible_timeout(ts->cmd_wq,
						     !READ_ONCE(ts->cmd_executing),
						     msecs_to_jiffies(SEC_TS_CMD_WAIT_MS));
		if (t < 0)
			return t;
		if (!t)
			return -EBUSY;
		mutex_lock(&ts->cmd_lock);
	}
	ts->cmd_state = SEC_CMD_WAITING;
	n = sysfs_emit(buf, "%s\n", ts->cmd_result);
	if (ts->cmd_running)
		sec_ts_cmd_exit_locked(ts);
	mutex_unlock(&ts->cmd_lock);
	return n;
}
static DEVICE_ATTR_RO(cmd_result);

static ssize_t cmd_list_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sec_ts *ts = dev_get_drvdata(dev);
	size_t i;
	int n = 0;

	for (i = 0; i < ARRAY_SIZE(sec_ts_cmds); i++)
		if (sec_ts_cmds[i].listed && (!sec_ts_cmds[i].hw6 || ts->hw6))
			n += sysfs_emit_at(buf, n, "%s\n", sec_ts_cmds[i].name);
	return n;
}
static DEVICE_ATTR_RO(cmd_list);

/* hw6: 4.9 scrub_pos (0444): "<scrub_id> <x> <y>" of the last gesture, x/y then reset */
static ssize_t scrub_pos_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sec_ts *ts = dev_get_drvdata(dev);
	ssize_t n;

	mutex_lock(&ts->event_lock);
	n = sysfs_emit(buf, "%u %u %u", ts->scrub_id, ts->scrub_x, ts->scrub_y);
	ts->scrub_x = 0;
	ts->scrub_y = 0;
	mutex_unlock(&ts->event_lock);
	return n;
}
static DEVICE_ATTR_RO(scrub_pos);

/*
 * r1 S2: lp_fallback (0444): "<0|1> <refusals this screen off>
 * <refused suspends> <fallbacks>". 1 = low power given up until the next
 * screen on, at the E9810_TLP_SUSPEND_TRIES-th suspend attempt in one
 * screen-off interval without the wanted low-power state or its wake source
 * (int14 r1: accepted attempts do not reset the count). The second field is
 * reset to 0 when the fallback is taken and at every screen on; the third
 * and fourth are totals since boot.
 */
static ssize_t lp_fallback_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sec_ts *ts = dev_get_drvdata(dev);
	ssize_t n;

	mutex_lock(&ts->screen_lock);
	n = sysfs_emit(buf, "%d %u %u %u\n", ts->lp_fallback, ts->susp_fails,
		       ts->susp_refusals, ts->fallbacks);
	mutex_unlock(&ts->screen_lock);
	return n;
}
static DEVICE_ATTR_RO(lp_fallback);

static struct attribute *sec_ts_cmd_attrs[] = {
	&dev_attr_cmd.attr,
	&dev_attr_cmd_status.attr,
	&dev_attr_cmd_result.attr,
	&dev_attr_cmd_list.attr,
	NULL,
};
ATTRIBUTE_GROUPS(sec_ts_cmd);

static struct attribute *sec_ts_hw6_attrs[] = {
	&dev_attr_cmd.attr,
	&dev_attr_cmd_status.attr,
	&dev_attr_cmd_result.attr,
	&dev_attr_cmd_list.attr,
	&dev_attr_scrub_pos.attr,
	&dev_attr_lp_fallback.attr,
	NULL,
};
ATTRIBUTE_GROUPS(sec_ts_hw6);

/*
 * Quiesce every hw2 producer: no new sysfs stores (device removed; kernfs
 * waits for running callbacks), the hook unpublished, the command and
 * S Pen works drained, no further mode writes (hw2_live clear; an IC reset
 * then re-sends only the base touch functions). Idempotent; called from
 * the managed cleanup (unbind, module removal) and .shutdown.
 */
static void sec_ts_hw2_stop(struct sec_ts *ts)
{
	unsigned long flags;

	if (!ts->hw2)
		return;
	if (ts->sec_dev) {
		crownlte_sec_device_destroy(ts->sec_dev);
		ts->sec_dev = NULL;
	}
	spin_lock_irqsave(&sec_ts_spen_lock, flags);
	if (sec_ts_spen_ts == ts)
		sec_ts_spen_ts = NULL;
	spin_unlock_irqrestore(&sec_ts_spen_lock, flags);
	mutex_lock(&ts->mode_lock);
	ts->hw2_live = false;
	mutex_unlock(&ts->mode_lock);
	mutex_lock(&ts->cmd_lock);
	ts->cmd_dead = true;	/* no further owner: nothing queues the work */
	ts->q_len = 0;
	mutex_unlock(&ts->cmd_lock);
	cancel_work_sync(&ts->cmd_work);
	cancel_work_sync(&ts->spen_work);
	wake_up_all(&ts->cmd_wq);
}

static void sec_ts_hw2_release(void *data)
{
	sec_ts_hw2_stop(data);
}

/*
 * Probe end, IC running, only with samsung,hw2-touch-cmd: sysfs + hook.
 * Registered after the IRQ, so the managed cleanup runs before the IRQ is
 * freed and before @ts is freed. Failures here never fail the probe.
 */
static void sec_ts_hw2_init(struct sec_ts *ts)
{
	struct device *dev = &ts->client->dev;
	unsigned long flags;
	size_t i, listed = 0;

	if (!ts->hw2)
		return;
	if (devm_add_action_or_reset(dev, sec_ts_hw2_release, ts)) {
		dev_err(dev, "hw2 selftest: touch FAIL stage=cleanup err=-ENOMEM\n");
		return;
	}
	mutex_lock(&ts->mode_lock);
	ts->hw2_live = true;
	mutex_unlock(&ts->mode_lock);
	for (i = 0; i < ARRAY_SIZE(sec_ts_cmds); i++)
		listed += sec_ts_cmds[i].listed;
	/* no parent: the vendor policy labels /sys/devices/virtual/sec/tsp */
	ts->sec_dev = crownlte_sec_device_create(NULL, ts, ts->hw6 ? sec_ts_hw6_groups :
						 sec_ts_cmd_groups, "tsp");
	if (IS_ERR(ts->sec_dev)) {
		dev_err(dev, "hw2 selftest: touch FAIL stage=sysfs err=%ld\n",
			PTR_ERR(ts->sec_dev));
		ts->sec_dev = NULL;
	}
	spin_lock_irqsave(&sec_ts_spen_lock, flags);
	sec_ts_spen_ts = ts;
	spin_unlock_irqrestore(&sec_ts_spen_lock, flags);
	queue_work(system_highpri_wq, &ts->spen_work);	/* a request made before the probe */
	if (ts->sec_dev)
		dev_info(dev, "hw2 selftest: touch PASS sec/tsp cmd interface (%zu commands listed), S Pen scan-mode hook registered, functions %2ph\n",
			 listed, ts->touch_func);
}

static int sec_ts_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct sec_ts *ts;
	unsigned int now;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -EIO;

	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;
	ts->buf = devm_kzalloc(dev, SEC_TS_MAX_EVENTS * SEC_TS_EVENT_BUFF_SIZE,
			       GFP_KERNEL);
	if (!ts->buf)
		return -ENOMEM;
	ts->client = client;
	mutex_init(&ts->i2c_lock);
	mutex_init(&ts->event_lock);
	mutex_init(&ts->mode_lock);
	mutex_init(&ts->cmd_lock);
	init_waitqueue_head(&ts->cmd_wq);
	INIT_WORK(&ts->spen_work, sec_ts_spen_work);
	INIT_WORK(&ts->cmd_work, sec_ts_cmd_work);
	INIT_DELAYED_WORK(&ts->storm_work, sec_ts_storm_work);
	ts->storm_backoff_ms = SEC_TS_STORM_BACKOFF_MS;
	ts->hw2 = device_property_read_bool(dev, "samsung,hw2-touch-cmd");
	/* hw6 needs the hw2 command interface */
	ts->hw6 = ts->hw2 && device_property_read_bool(dev, "samsung,hw6-touch-lp");
	ts->charger_mode = SEC_TS_CHARGER_MODE_NO;	/* 4.9 default */
	ts->spen_mode = CROWNLTE_SPEN_GLOBAL_SCAN;
	ts->spen_valid = true;				/* IC boots in global scan */
	strscpy(ts->cmd_result, "NA", sizeof(ts->cmd_result));
	INIT_DELAYED_WORK(&ts->selftest_work, sec_ts_selftest_work);
	ts->selftest = device_property_read_bool(dev, "samsung,touch-selftest");
	ts->power_ctl = device_property_read_bool(dev, "samsung,acpm-touch-power");
	ts->power_err = -ENODATA;
	i2c_set_clientdata(client, ts);

	/* ASIS: requesting it as an input would undo the EINT pin function. */
	ts->irq_gpio = devm_gpiod_get(dev, "irq", GPIOD_ASIS);
	if (IS_ERR(ts->irq_gpio))
		return dev_err_probe(dev, PTR_ERR(ts->irq_gpio), "irq gpio\n");
	if (client->irq <= 0)
		return dev_err_probe(dev, -EINVAL, "no interrupt\n");

	/* before the rails go on: no early return may leave them on */
	if (ts->selftest) {
		ret = devm_add_action_or_reset(dev, sec_ts_cancel_selftest, ts);
		if (ret)
			return ret;
	}

	if (ts->power_ctl) {
		ret = sec_ts_power_up(ts);
		if (ret == -EPROBE_DEFER)
			return ret;
	}

	if (ts->selftest) {
		now = jiffies_to_msecs(jiffies - INITIAL_JIFFIES);
		schedule_delayed_work(&ts->selftest_work,
				      msecs_to_jiffies(now < SEC_TS_SELFTEST_MS ?
						       SEC_TS_SELFTEST_MS - now : 0));
	}

	dev_info(dev, "stage 1 (no firmware update), power control %s, irq %d, line %d\n",
		 ts->power_ctl ? (ts->powered ? "on (rails on)" : "on (rails off)") :
				 "off", client->irq,
		 gpiod_get_raw_value_cansleep(ts->irq_gpio));

	ret = sec_ts_identify(ts);
	/* No answer right after our own power-on: one power cycle (4.9 reset: off, 30 ms, on). */
	if (ret && ts->state == SEC_TS_ABSENT && ts->powered) {
		dev_warn(dev, "no answer after power-on, power cycling once\n");
		sec_ts_power_off(ts, "retry");
		msleep(30);
		if (!ts->powered && !sec_ts_power_up(ts))
			ret = sec_ts_identify(ts);
	}
	/* Detection failures keep the device bound so the self-test reports. */
	if (ret) {
		sec_ts_power_off(ts, "probe failed: identify");
		return 0;
	}

	ret = sec_ts_start(ts);
	if (ret) {
		ts->state = SEC_TS_FAILED;
		sec_ts_power_off(ts, "probe failed: start");
		return 0;
	}
	if (ts->hw6)
		sec_ts_hw6_probe(ts);

	ret = sec_ts_input_init(ts);
	if (ret) {
		sec_ts_power_off(ts, "probe failed: input");
		return dev_err_probe(dev, ret, "input device\n");
	}

	/* Trigger (level low, 4.9 sec,irq_type 0x2008) comes from DT. */
	ret = devm_request_threaded_irq(dev, client->irq, NULL, sec_ts_irq_thread,
					IRQF_ONESHOT, SEC_TS_DRV_NAME, ts);
	if (ret) {
		sec_ts_power_off(ts, "probe failed: irq");
		return dev_err_probe(dev, ret, "irq %d\n", client->irq);
	}

	ts->state = SEC_TS_RUNNING;
	mutex_init(&ts->screen_lock);
	INIT_DELAYED_WORK(&ts->screen_work, sec_ts_screen_work);
	ts->follow_display = device_property_read_bool(dev, "samsung,touch-follow-display");
	if (ts->follow_display) {
		ts->disp_nb.notifier_call = sec_ts_display_event;
		/* applies the current display state before it returns (S11) */
		ret = exynos9810_display_register_notifier(&ts->disp_nb);
		if (!ret) {
			ts->disp_hooked = true;
			ret = devm_add_action_or_reset(dev, sec_ts_display_unhook, ts);
		}
		if (ret) {
			dev_warn(dev, "display notifier: %d, touch stays on at screen off\n", ret);
			ts->follow_display = false;
		}
	}
	dev_info(dev, "running%s\n", ts->follow_display ?
		 ", sensing follows the screen (sleep-2)" : "");
	/* hw6: low power needs the screen notifier (and the hw2 commands) */
	if (ts->hw6) {
		if (ts->follow_display)
			device_init_wakeup(dev, true);	/* 4.9 probe */
		/* the notifier, the PM callbacks and the IRQ thread read it */
		mutex_lock(&ts->screen_lock);
		WRITE_ONCE(ts->hw6_lp, ts->follow_display);
		mutex_unlock(&ts->screen_lock);
		if (!ts->hw6_lp)
			dev_err(dev, "hw6 selftest: touch LP FAIL stage=screen (no samsung,touch-follow-display notifier): gestures not offered\n");
		else if (!ts->use_sponge)
			dev_err(dev, "hw6 selftest: touch LP FAIL stage=sponge (library %*ph does not match the model): gestures not offered (4.9 VENDOR mode)\n",
				SEC_TS_SPONGE_INFO_LEN, ts->sponge_info);
		else
			dev_info(dev, "hw6 selftest: touch LP PASS sponge library \"%.4s\", flags %#04x%s, wake IRQ %d, commands spay/aod/singletap/aod_rect\n",
				 ts->sponge_info, ts->lp_mode,
				 ts->force_key ? " (FORCE_KEY: low power at every screen off)" : "",
				 client->irq);
		/* a probe after the screen off: the gesture state applies now */
		if (ts->hw6_lp)
			sec_ts_lp_kick(ts);
	}
	/*
	 * integration-12: hw2 after the notifier. Both register managed
	 * cleanups after the IRQ; at unbind hw2's runs first (sec/tsp gone,
	 * cmd/S Pen works drained), then the display unhook (screen work).
	 */
	sec_ts_hw2_init(ts);
	return 0;
}

/*
 * ---- crownlte sleep-2: touch at screen off / on (Documentation/crownlte/
 * sleep-2.md section 4) ----
 * 4.9 (sec_ts.c touch_fb_notifier_callback() -> input_close/open) turns the
 * IC off at the screen off, or into its low-power mode when userspace set
 * lowpower_mode for double-tap/AOD (not supported here: no such mode is
 * set). This driver may power the rails on only twice per boot (ACPM touch
 * policy, ACPM_MFD_TOUCH_MAX_ON), so instead of the rail power-off it stops
 * the IC's sensing: IRQ off, SENSE_OFF (0x11, the 4.9 opcode), every finger
 * released; the screen on sends SENSE_ON (0x10), drains stale events and
 * re-enables the IRQ. No PMIC access.
 */
/*
 * Sol R1-S9: what is wanted (screen off, system suspend) and what the IC
 * acknowledged are kept apart; e9810_ts_plan() gives the steps. A failed
 * SENSE_OFF or SENSE_ON stops there (the IRQ stays off) and is retried
 * (screen_work, freezable: never during a system sleep) while it is still
 * wanted, at 100 ms doubling up to 5 s.
 */
#define SEC_TS_SCREEN_RETRY_MS		100
#define SEC_TS_SCREEN_RETRY_MAX_MS	5000

/*
 * int12 r1 (Sol S1/S2), screen_lock held: re-send the runtime modes (hw2:
 * cover, functions, S Pen written explicitly, dead zone, brush, touchable
 * area, charger; else the touch functions). The dirty flag is cleared
 * before the writes, so a reset reported meanwhile by the IRQ thread keeps
 * it set; any failed write sets it again.
 */
static int sec_ts_screen_modes(struct sec_ts *ts)
{
	int r;

	atomic_set(&ts->modes_dirty, 0);
	r = ts->hw2 ? sec_ts_reapply_modes(ts, false) :
		sec_ts_write(ts, SEC_TS_CMD_SET_TOUCHFUNCTION, ts->touch_func, 2);
	if (r)
		atomic_set(&ts->modes_dirty, 1);
	return r;
}

/* screen_lock held: sensing is on and wanted (the modes matter now) */
static bool sec_ts_sensing_on(struct sec_ts *ts)
{
	return !ts->sense_off && !ts->scr_irq_off && !ts->want_off && !ts->pm_suspended;
}

static void sec_ts_screen_apply(struct sec_ts *ts, const char *why)
{
	struct e9810_tlp_state st;
	unsigned int a, ms, i;
	const char *step = "";
	bool modes_tried = false, lp_target;
	int ret = 0;

	lockdep_assert_held(&ts->screen_lock);
	if (ts->state != SEC_TS_RUNNING || ts->state_stopping)
		return;
	/* int12: an IC reset may have undone the SENSE_OFF: send it again */
	if (atomic_xchg(&ts->ic_reset_off, 0)) {
		ts->sense_off = false;
		/*
		 * hw6: and it left the low-power mode and lost every sponge
		 * parameter (e9810_tlp_ic_reset(): r1 S4, the rect is dirty).
		 */
		if (ts->hw6) {
			ts->lp_ic = false;
			ts->lp_ok = false;
			ts->aod_ic = -1;
			ts->rect_dirty = true;
			WRITE_ONCE(ts->lp_active, false);
		}
	}
	sec_ts_tlp_state(ts, &st);
	/* without a gesture (and no low-power state) this is sleep-2's e9810_ts_plan() */
	a = e9810_tlp_plan(&st);
	lp_target = e9810_tlp_lp_target(&st);
	for (i = 0; i < E9810_TLP_NSTEPS; i++) {
		unsigned int b = e9810_tlp_order[i];

		if (!(a & b))
			continue;
		switch (b) {
		case E9810_TLP_WAKE_OFF:
			sec_ts_wake(ts, false);
			break;
		case E9810_TLP_IRQ_OFF:
			disable_irq(ts->client->irq);
			ts->scr_irq_off = true;
			WRITE_ONCE(ts->lp_drop_coords, false);	/* no events from here */
			mutex_lock(&ts->event_lock);
			sec_ts_release_all(ts);
			mutex_unlock(&ts->event_lock);
			break;
		case E9810_TLP_LP_EXIT:
			step = "low-power exit";
			ret = sec_ts_lp_exit(ts);
			if (ret) {
				ts->lp_errs++;
				goto retry;
			}
			if (crownlte_loglimit(&sec_ts_screen_ll))
				dev_info(&ts->client->dev, "low power off (%s)\n", why);
			/* 4.9 input_open after the LPM exit: the runtime modes (int12) */
			if (!ts->want_off && !ts->pm_suspended) {
				sec_ts_screen_modes(ts);
				modes_tried = true;
			}
			break;
		case E9810_TLP_SENSE_OFF:
			step = "SENSE_OFF";
			ret = sec_ts_write(ts, SEC_TS_CMD_SENSE_OFF, NULL, 0);
			if (ret)
				goto retry;
			ts->sense_off = true;
			ts->screen_offs++;
			if (crownlte_loglimit(&sec_ts_screen_ll))
				dev_info(&ts->client->dev, "sensing off (%s): SENSE_OFF ok, IRQ off\n", why);
			else
				dev_dbg(&ts->client->dev, "sensing off (%s): SENSE_OFF ok, IRQ off\n", why);
			break;
		case E9810_TLP_SENSE_ON:
			step = "SENSE_ON";
			ret = sec_ts_write(ts, SEC_TS_CMD_SENSE_ON, NULL, 0);
			if (ret)
				goto retry;		/* the IRQ stays off */
			ts->sense_off = false;
			ts->screen_ons++;
			/*
			 * integration-12: 4.9 powers the IC off at the screen off and runs
			 * sec_ts_reinit() at every screen on. Here the IC only stopped
			 * sensing, but an IC reset while the IRQ was off is never seen
			 * (the drain below discards its event) and loses the volatile
			 * modes: re-send them now (hw2: cover, functions, S Pen, dead
			 * zone, brush, touchable area, charger; else the functions). r1
			 * (Sol S1): a failure keeps the modes dirty and is retried below,
			 * on its own; the screen on goes on.
			 */
			sec_ts_screen_modes(ts);
			modes_tried = true;
			break;
		case E9810_TLP_LP_ENTER:
			step = "low-power entry";
			ret = sec_ts_lp_enter(ts, &st);
			if (ret) {
				ts->lp_errs++;
				goto retry;		/* the IRQ stays off */
			}
			if (crownlte_loglimit(&sec_ts_screen_ll))
				dev_info(&ts->client->dev, "low power on (%s): flags %#04x, 0x9B %d\n", why,
					 ts->ic_flags, ts->aod_ic);
			break;
		case E9810_TLP_LP_SYNC:
			step = "low-power AOD settings";
			ret = sec_ts_lp_sync(ts, &st);
			if (ret) {
				ts->lp_errs++;
				goto retry;
			}
			break;
		case E9810_TLP_IRQ_ON:
			/* low power: no drain, the entry cleared the queue and gestures count */
			if (!lp_target)
				sec_ts_drain_pending(ts);
			ts->scr_irq_off = false;
			enable_irq(ts->client->irq);
			if (lp_target)
				break;
			if (crownlte_loglimit(&sec_ts_screen_ll))
				dev_info(&ts->client->dev, "sensing on (%s)%s\n", why,
					 a & E9810_TLP_SENSE_ON ? ": SENSE_ON ok" : "");
			else
				dev_dbg(&ts->client->dev, "sensing on (%s)%s\n", why,
					a & E9810_TLP_SENSE_ON ? ": SENSE_ON ok" : "");
			break;
		case E9810_TLP_WAKE_ON:
			step = "wake source";
			ret = sec_ts_wake(ts, true);
			if (ret)
				goto retry;
			break;
		}
	}
	ts->screen_retries = 0;
	/*
	 * int12 r1 (Sol S1): modes not in the IC (a failed restore after a
	 * SENSE_ON, or from the IC-reset path) are retried whatever sense_off
	 * says (it is already false after a successful SENSE_ON), while
	 * sensing is on; with the screen off the next SENSE_ON sends them.
	 */
	if (!atomic_read(&ts->modes_dirty)) {
		ts->modes_retries = 0;
		return;
	}
	if (!sec_ts_sensing_on(ts))
		return;
	if (!modes_tried && !sec_ts_screen_modes(ts)) {
		dev_info(&ts->client->dev, "runtime modes restored (%s) after %u retries\n",
			 why, ts->modes_retries);
		ts->modes_retries = 0;
		return;
	}
	ts->modes_errs++;
	ms = min_t(unsigned int, SEC_TS_SCREEN_RETRY_MS << min(ts->modes_retries, 6U),
		   SEC_TS_SCREEN_RETRY_MAX_MS);
	ts->modes_retries++;
	dev_err(&ts->client->dev, "runtime modes not restored (%s): retry %u in %u ms\n",
		why, ts->modes_retries, ms);
	queue_delayed_work(system_freezable_wq, &ts->screen_work, msecs_to_jiffies(ms));
	return;

retry:
	ts->screen_errs++;
	ms = min_t(unsigned int, SEC_TS_SCREEN_RETRY_MS << min(ts->screen_retries, 6U),
		   SEC_TS_SCREEN_RETRY_MAX_MS);
	ts->screen_retries++;
	dev_warn_ratelimited(&ts->client->dev, "%s (%s) failed: %d, retry %u in %u ms\n",
			     step, why, ret, ts->screen_retries, ms);
	queue_delayed_work(system_freezable_wq, &ts->screen_work, msecs_to_jiffies(ms));
}

static void sec_ts_screen_work(struct work_struct *work)
{
	struct sec_ts *ts = container_of(to_delayed_work(work), struct sec_ts, screen_work);

	mutex_lock(&ts->screen_lock);
	sec_ts_screen_apply(ts, "retry");
	mutex_unlock(&ts->screen_lock);
}

/*
 * Display notifier; the registration itself delivers the current state
 * (Sol R1-S11), so a probe after the screen off starts with sensing off.
 */
static int sec_ts_display_event(struct notifier_block *nb, unsigned long ev, void *data)
{
	struct sec_ts *ts = container_of(nb, struct sec_ts, disp_nb);

	if (ev != EXYNOS9810_DISPLAY_OFF && ev != EXYNOS9810_DISPLAY_ON)
		return NOTIFY_DONE;
	mutex_lock(&ts->screen_lock);
	ts->want_off = ev == EXYNOS9810_DISPLAY_OFF;
	/* r1 S2: a screen on ends a low-power fallback; the next screen off tries again */
	if (!ts->want_off && (ts->lp_fallback || ts->susp_fails)) {
		if (ts->lp_fallback)
			dev_info(&ts->client->dev, "low power fallback cleared (screen on)\n");
		ts->lp_fallback = false;
		ts->susp_fails = 0;
	}
	sec_ts_screen_apply(ts, ts->want_off ? "screen off" : "screen on");
	mutex_unlock(&ts->screen_lock);
	return NOTIFY_OK;
}

/*
 * A system sleep with the screen still on: sensing off first (4.9 too).
 * r1 S2: with low power wanted, the sleep waits until it is established
 * (entry with the wanted settings, IRQ live, wake armed as its policy):
 * the screen work is frozen during the sleep, so a failure now would last
 * the whole sleep. -EBUSY aborts this suspend (no .resume follows: the
 * state is restored here) at most E9810_TLP_SUSPEND_TRIES - 1 times per
 * screen-off interval (int14 r1: an accepted attempt does not refill it,
 * since another device may still abort that suspend; only the screen on
 * resets ts->susp_fails); then low power is given up until the next
 * screen on (SENSE_OFF, wake off; their failure does not block, as
 * int13), logged and shown in sysfs lp_fallback. A broken IC never blocks
 * sleep for long.
 */
static int sec_ts_pm_suspend(struct device *dev)
{
	struct sec_ts *ts = dev_get_drvdata(dev);
	struct e9810_tlp_state st;
	int ret = 0;

	if (!ts || !ts->follow_display)
		return 0;
	mutex_lock(&ts->screen_lock);
	ts->pm_suspended = true;
	sec_ts_screen_apply(ts, "system suspend");
	if (READ_ONCE(ts->hw6_lp) && ts->state == SEC_TS_RUNNING && !ts->state_stopping) {
		sec_ts_tlp_state(ts, &st);
		switch (e9810_tlp_suspend_decide(&st, &ts->susp_fails)) {
		case E9810_TLP_SUSP_ABORT:
			ts->susp_refusals++;
			ts->pm_suspended = false;
			dev_warn(&ts->client->dev, "suspend refused: low power not established (entry %d, flags %#04x/%#04x, irq %s, wake %d/%d), try %u of %u\n",
				 st.lp_ok, st.ic_flags, st.want_flags,
				 st.irq_off ? "off" : st.storm ? "storm-masked" : "on",
				 st.wake_on, st.may_wake, ts->susp_fails, E9810_TLP_SUSPEND_TRIES);
			ret = -EBUSY;
			break;
		case E9810_TLP_SUSP_FALLBACK:
			ts->lp_fallback = true;
			ts->fallbacks++;
			dev_err(&ts->client->dev, "LOW POWER GIVEN UP until the screen on: %u suspend attempts without it this screen off (entry %d, flags %#04x/%#04x, wake %d/%d); sensing off, no gesture wake (sysfs lp_fallback)\n",
				E9810_TLP_SUSPEND_TRIES, st.lp_ok, st.ic_flags, st.want_flags,
				st.wake_on, st.may_wake);
			sec_ts_screen_apply(ts, "low power fallback");
			break;
		default:
			break;
		}
	}
	mutex_unlock(&ts->screen_lock);
	return ret;
}

static int sec_ts_pm_resume(struct device *dev)
{
	struct sec_ts *ts = dev_get_drvdata(dev);

	if (!ts || !ts->follow_display)
		return 0;
	mutex_lock(&ts->screen_lock);
	ts->pm_suspended = false;
	/* want_off follows the display notifier: still off -> stays off */
	sec_ts_screen_apply(ts, "system resume");
	mutex_unlock(&ts->screen_lock);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(sec_ts_pm_ops, sec_ts_pm_suspend, sec_ts_pm_resume);

/*
 * Idempotent (integration-12): from the managed cleanup and from .shutdown.
 * After it no notifier call and no screen work runs; the work is drained
 * (it re-queues only from apply, which runs only from the notifier, the
 * PM callbacks and the work itself).
 */
static void sec_ts_display_unhook(void *data)
{
	struct sec_ts *ts = data;

	if (ts->disp_hooked) {
		exynos9810_display_unregister_notifier(&ts->disp_nb);
		ts->disp_hooked = false;
	}
	/*
	 * int12 r1: the IRQ thread queues the screen work (IC reset); after
	 * this flag and the IRQ sync no handler can, and the drain is final.
	 */
	WRITE_ONCE(ts->screen_dead, true);
	if (ts->client->irq > 0)
		synchronize_irq(ts->client->irq);
	cancel_delayed_work_sync(&ts->storm_work);	/* r1 S6; queued only while !screen_dead */
	cancel_delayed_work_sync(&ts->screen_work);
}

/* 4.9 sec_ts_shutdown() -> sec_ts_remove() -> power(off): LDO43 first. */
static void sec_ts_shutdown(struct i2c_client *client)
{
	struct sec_ts *ts = i2c_get_clientdata(client);

	if (!ts || !ts->power_ctl || !ts->powered)
		return;
	/* integration-12: every producer drained before the rails go: hw2 cmd/S Pen, screen */
	sec_ts_hw2_stop(ts);
	if (ts->follow_display) {
		mutex_lock(&ts->screen_lock);
		ts->state_stopping = true;	/* no apply after this */
		sec_ts_wake(ts, false);		/* hw6: no wake / 0x60c requirement left */
		mutex_unlock(&ts->screen_lock);
		sec_ts_display_unhook(ts);
	}
	if (ts->state == SEC_TS_RUNNING)
		disable_irq(client->irq);
	cancel_delayed_work_sync(&ts->selftest_work);
	sec_ts_power_off(ts, "shutdown");
}

static const struct of_device_id sec_ts_of_match[] = {
	{ .compatible = "samsung,sec-ts-y771" },
	{ }
};
MODULE_DEVICE_TABLE(of, sec_ts_of_match);

static const struct i2c_device_id sec_ts_id[] = {
	{ SEC_TS_DRV_NAME },
	{ }
};
MODULE_DEVICE_TABLE(i2c, sec_ts_id);

static struct i2c_driver sec_ts_driver = {
	.driver = {
		.name = SEC_TS_DRV_NAME,
		.of_match_table = sec_ts_of_match,
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
		.pm = pm_sleep_ptr(&sec_ts_pm_ops),
		/* no unbind/rebind power cycles from sysfs */
		.suppress_bind_attrs = true,
	},
	.probe = sec_ts_probe,
	.shutdown = sec_ts_shutdown,
	.id_table = sec_ts_id,
};
module_i2c_driver(sec_ts_driver);

MODULE_DESCRIPTION("Samsung sec_ts Y771 touchscreen, crownlte (no firmware update)");
MODULE_LICENSE("GPL");
