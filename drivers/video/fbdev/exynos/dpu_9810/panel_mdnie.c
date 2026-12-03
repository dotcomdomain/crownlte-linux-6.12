// SPDX-License-Identifier: GPL-2.0
/*
 * Galaxy Note9 (crownlte) S6E3HA8 "crown_a3_s0" mDNIe and the read-only
 * Samsung panel information nodes, for the adopt-mode DECON driver.
 *
 * Port of the owner's 4.9 kernel (/root/crownlte-hid-kernel)
 * drivers/video/fbdev/exynos/panel/mdnie.c with the s6e3ha8.c maptbl
 * callbacks and the s6e3ha8_crown_a3_s0_panel_mdnie.h tables
 * (CONFIG_EXYNOS_DECON_MDNIE_LITE, CONFIG_SUPPORT_AFC, CONFIG_SUPPORT_HMD,
 * no CONFIG_TDMB), and of the read-only lcd sysfs.c nodes. Userspace sees
 * the 4.9 paths:
 *
 *   /sys/devices/platform/panel_drv@001/lcd/panel          (class lcd "panel")
 *   /sys/devices/platform/panel_drv@001/lcd/panel/mdnie    (class mdnie "mdnie")
 *
 * which the vendor genfscon labels (sysfs_lcd_writable for mdnie/{mode,
 * accessibility,sensorRGB,lux}, sysfs_lcd for window_type) and the Lineage
 * LiveDisplay HAL (mode, accessibility, lux, sensorRGB) use.
 *
 * What goes to the panel is the 4.9 MDNIE_SET_SEQ + AFC sequence
 * (crown_a3_s0_mdnie_cmdtbl, crown_a3_s0_afc_{off,on}_cmdtbl), volatile
 * registers only:
 *
 *   F0 5A 5A               level 2 key on
 *   DF <55 bytes>          mDNIe 0 (incl. SCR white at 49/51/53)
 *   DE <187 bytes>         mDNIe 1
 *   DD <19 bytes>          mDNIe 2 (byte 16 = 00 when "trans" is off)
 *   F0 A5 A5               level 2 key off
 *   F0 5A 5A / E2 00 / F0 A5 A5            AFC off (afc_on = 0, the default)
 *   F0 5A 5A / E2 <44 bytes> / F0 A5 A5    AFC on (fixed 32 bytes + 12 ROI)
 *
 * mipi_write() transport as panel_bright.c: 1 byte = DCS short (05), longer
 * = DCS long (39). Before the first write the panel information is read the
 * way 4.9's crown_a3_s0_res_init_cmdtbl reads it (keys 1/2/3 on, A1, A1@4,
 * D6, C9@1, keys off), plus the ID (04) and RDDPM (0A). Nothing here writes
 * MTP/OTP/flash (POC), gamma, power, sleep, display on/off, reset, timing
 * or DSC: owner gate G-PANEL-NVM is refused, not implemented.
 *
 * Writes happen only from one work item, inside the DECON command window
 * (dpu_cmd_window_begin(): hw_lock, TE trigger masked, no frame in flight)
 * and under d->panel_lock (serialised with the brightness, status, ALPM and
 * recovery sequences), and only after RDDPM in that same window shows the
 * panel in normal display (sleep out, display on, not idle/partial). The
 * work runs on system_freezable_wq and a PM notifier keeps it off between
 * suspend prepare and resume; after resume, after a panel recovery (4.9:
 * mdnie_disable()/mdnie_enable() around a power cycle) and after the ALPM
 * cycle the current state is sent again. Failures retry with a bounded
 * backoff; a later change or event tries again.
 *
 * Deliberate differences from 4.9 (all input validation; 4.9 accepted and
 * truncated or half-parsed): sensorRGB needs three values 0..255,
 * accessibility with a bad count returns -EINVAL (4.9 returned the count of
 * parsed fields as a byte count), hmt_color_temperature refuses
 * HMD_MDNIE_MAX. The coordinate maths runs in 64 bit (same results for
 * every coordinate 4.9 handles without int overflow). No ALPM blocking
 * (the panel is never in 4.9's ALPM state here), no COPR restart, no
 * /efs read (4.9 DPUI notifier) and no tuning-file path.
 */
#include <linux/ctype.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/fb.h>
#include <linux/kernel.h>
#include <linux/lcd.h>
#include <linux/math64.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/suspend.h>
#include <linux/sysfs.h>
#include <video/mipi_display.h>
#include <soc/samsung/crownlte_loglimit.h>

#include "panel_bright.h"

#define DPU_MD_PFX	"panel-mdnie: "

/* 4.9 mdnie.h enums (values are the sysfs ABI) */
enum { MD_DYNAMIC, MD_STANDARD, MD_NATURAL, MD_MOVIE, MD_AUTO, MD_MODE_MAX };
enum {
	MD_UI = 0, MD_VIDEO_NORMAL = 1, MD_CAMERA = 4, MD_NAVI, MD_GALLERY, MD_VT,
	MD_BROWSER, MD_EBOOK, MD_EMAIL, MD_GAME_LOW, MD_GAME_MID, MD_GAME_HIGH,
	MD_VIDEO_ENHANCER, MD_VIDEO_ENHANCER_THIRD, MD_HMD_8, MD_HMD_16,
	MD_SCENARIO_MAX, MD_DMB_NORMAL = 20,
};
enum { MD_ACC_OFF, MD_NEGATIVE, MD_COLOR_BLIND, MD_SCREEN_CURTAIN, MD_GRAYSCALE,
       MD_GRAYSCALE_NEGATIVE, MD_COLOR_BLIND_HBM, MD_ACC_MAX };
enum { MD_HMD_OFF, MD_HMD_3000K, MD_HMD_4000K, MD_HMD_5000K, MD_HMD_6500K,
       MD_HMD_7500K, MD_HMD_MAX };
enum { MD_HDR_OFF, MD_HDR_1, MD_HDR_2, MD_HDR_3, MD_HDR_MAX };
enum { MD_SCR_NONE, MD_SCR_COORD, MD_SCR_LDU, MD_SCR_SENSOR, MD_SCR_MAX };
enum { MD_WCRD_ADAPTIVE, MD_WCRD_D65 };
enum { MD_TRANS_OFF, MD_TRANS_ON };
/* mdnie_current_state() results */
enum { MDM_OFF, MDM_BYPASS, MDM_ACCESSIBILITY, MDM_LIGHT_NOTIFICATION, MDM_COLOR_LENS,
       MDM_HDR, MDM_HMD, MDM_NIGHT, MDM_HBM, MDM_DMB, MDM_SCENARIO, MDM_MAX };

#define MD_LEN			261	/* S6E3HA8_MDNIE_LEN */
#define MD_DF_LEN		55	/* S6E3HA8_MDNIE_0_LEN */
#define MD_DE_LEN		187	/* S6E3HA8_MDNIE_1_LEN */
#define MD_DD_LEN		19	/* S6E3HA8_MDNIE_2_LEN */
#define MD_SCR_CR_OFS		31	/* also NIGHT_MODE_OFS / COLOR_LENS_OFS */
#define MD_SCR_WR_OFS		49
#define MD_SCR_LEN		24	/* MAX_MDNIE_SCR_LEN */
#define MD_TRANS_OFS		16	/* in DD */
#define MD_AFC_LEN		44
#define MD_AFC_ROI_OFS		32
#define MD_AFC_ROI_LEN		12
#define MD_LDU_MAX		6
#define MD_NIGHT_LEVEL_MAX	12
#define MD_NIGHT_LEN		24
#define MD_LENS_COLOR_MAX	12
#define MD_LENS_LEVEL_MAX	9
#define MD_LENS_LEN		24
#define MD_MIN_WRGB_OFS		(-40)
#define MD_MIN_WCRD_X		2930
#define MD_MAX_WCRD_X		3060
#define MD_MIN_WCRD_Y		3050
#define MD_MAX_WCRD_Y		3260

#include "panel_mdnie_tables.h"

#define MD_RETRY_MAX		5	/* then wait for the next change / event */
#define MD_RETRY_MS		200	/* doubled per retry: 0.2 .. 3.2 s */
#define MD_GAP_MS		50	/* between two applies: commits get the DECON */
#define MD_INFO_TRIES		3	/* panel information read attempts */
#define MD_KEYOFF_TRIES		3	/* key-off attempts per key, in one window */
#define MD_KEYOFF_MAX		5	/* windows with a key still on: then failed */
/* key bits: the shared dpu_dev.panel_keys_left ones */
#define MD_KEY2			DPU_KEY2

struct md_props {
	u32 scenario, mode, bypass, hbm, hmd, night, night_level;
	u32 color_lens, color_lens_color, color_lens_level, hdr, light_notification;
	u32 accessibility, ldu, scr_white_mode, trans_mode;
	u8 scr[MD_SCR_LEN];
	u32 sz_scr;
	int wcrd_x, wcrd_y;
	u8 coord_wrgb[2][3], ssr_wrgb[3], cur_wrgb[3], def_wrgb[3];
	s8 def_wrgb_ofs[3];
	u8 afc_roi[MD_AFC_ROI_LEN];
	bool afc_on, update_sensorRGB;
};

/* panel information read in the first command window (4.9 res_init) */
struct md_info {
	int ret_id, ret;		/* -ENODATA: not read yet */
	u8 id[3], coord[4], date[7], code[5], octa[20];
};

struct dpu_mdnie {
	struct dpu_dev *d;
	struct mutex lock;		/* everything below except the work state */
	struct md_props p;
	struct md_info info;
	u8 cb_df[2][MD_DF_LEN];		/* color_blind(_hbm) DF, modified in place as 4.9 */
	/* the 4.9 static packet buffers: what a skipped maptbl leaves is resent */
	u8 df[1 + MD_DF_LEN], de[1 + MD_DE_LEN], dd[1 + MD_DD_LEN], e2[1 + MD_AFC_LEN];
	size_t e2_len;
	bool coord_valid, trans_restore, stopped, suspended, selftest_done;
	/*
	 * Sol R1-S7/R2-S4: keys whose off could not be confirmed go to the
	 * shared d->panel_keys_left (every command window turns them off
	 * first or is refused). After MD_KEYOFF_MAX windows with a key still
	 * possibly on, mDNIe stops (failed) until the recovery clears them.
	 */
	u32 keyoff_fail;
	bool failed;
	u32 req_seq, built_seq, done_seq;
	u32 info_tries, retries, napplied, nfail;
	unsigned long last_apply;	/* jiffies */
	struct delayed_work work;
	struct notifier_block pm_nb;
	struct platform_device *panel_pdev;
	struct lcd_device *lcd;
	struct device *mdev;
	bool class_registered;
};

static struct crownlte_loglimit md_ll_apply = CROWNLTE_LOGLIMIT_INIT("panel-mdnie applies", 20);
static struct crownlte_loglimit md_ll_store = CROWNLTE_LOGLIMIT_INIT("panel-mdnie sysfs stores", 40);

/* 4.9 CROWN_A3_S0_KEY1/KEY3_ENABLE (dpu9810.h: KEY1 is A5 A5) */
static const u8 md_key1_on[3] = DPU_KEY1_ON_PKT;
static const u8 md_key3_on[3] = DPU_KEY3_ON_PKT;

/* ---- names (4.9 mdnie.c, for the "mdnie" dump) ------------------------ */

static const char * const md_mode_name[MDM_MAX] = {
	[MDM_OFF] = "off", [MDM_BYPASS] = "bypass",
	[MDM_LIGHT_NOTIFICATION] = "light_notification",
	[MDM_ACCESSIBILITY] = "accessibility", [MDM_COLOR_LENS] = "color_lens",
	[MDM_HDR] = "hdr", [MDM_HMD] = "hmd", [MDM_NIGHT] = "night", [MDM_HBM] = "hbm",
	[MDM_DMB] = "dmb", [MDM_SCENARIO] = "scenario",
};
static const char * const md_scenario_mode_name[MD_MODE_MAX] = {
	"dynamic", "standard", "natural", "movie", "auto",
};
static const char * const md_scenario_name[MD_DMB_NORMAL + 1] = {
	[MD_UI] = "ui", [MD_VIDEO_NORMAL] = "video_normal", [MD_CAMERA] = "camera",
	[MD_NAVI] = "navi", [MD_GALLERY] = "gallery", [MD_VT] = "vt",
	[MD_BROWSER] = "browser", [MD_EBOOK] = "ebook", [MD_EMAIL] = "email",
	[MD_GAME_LOW] = "game_low", [MD_GAME_MID] = "game_mid", [MD_GAME_HIGH] = "game_high",
	[MD_VIDEO_ENHANCER] = "video_enhancer",
	[MD_VIDEO_ENHANCER_THIRD] = "video_enhancer_third",
	[MD_HMD_8] = "hmd_8", [MD_HMD_16] = "hmd_16", [MD_DMB_NORMAL] = "dmb_normal",
};
static const char * const md_acc_name[MD_ACC_MAX] = {
	"off", "negative", "color_blind", "screen_curtain", "grayscale",
	"grayscale_negative", "color_blind_hbm",
};
static const char * const md_scr_name[MD_SCR_MAX] = {
	"none", "coordinate", "adjust-ldu", "sensor-rgb",
};

static const char *md_name(const char * const *t, size_t n, u32 i)
{
	return i < n && t[i] ? t[i] : "(null)";
}

/* ---- 4.9 mdnie_current_state() / maptbl selection --------------------- */

static bool md_is_scenario_mode(const struct md_props *p)
{
	return p->scenario <= MD_VIDEO_NORMAL ||
	       (p->scenario >= MD_CAMERA && p->scenario < MD_SCENARIO_MAX);
}

static bool md_is_ldu_mode(const struct md_props *p)
{
	return p->ldu > 0 && p->ldu < MD_LDU_MAX;
}

static int md_current_state(const struct md_props *p)
{
	if (p->bypass)
		return MDM_BYPASS;
	if (p->light_notification)
		return MDM_LIGHT_NOTIFICATION;
	if (p->accessibility > MD_ACC_OFF && p->accessibility < MD_ACC_MAX)
		return MDM_ACCESSIBILITY;
	if (p->color_lens)
		return MDM_COLOR_LENS;
	if (p->hdr >= MD_HDR_1 && p->hdr < MD_HDR_MAX)
		return MDM_HDR;
	if (p->hmd >= MD_HMD_3000K && p->hmd < MD_HMD_MAX)
		return MDM_HMD;
	if (p->night)
		return MDM_NIGHT;
	if (p->hbm)
		return MDM_HBM;
	/* no CONFIG_TDMB: DMB_NORMAL_MODE falls through to "off" */
	if (md_is_scenario_mode(p))
		return MDM_SCENARIO;
	return MDM_OFF;
}

/*
 * The DF/DE/DD source row of the current state (mdnie_get_maptbl_index()
 * plus the crown_a3_s0_mdnie_maptbl rows). NULL: 4.9 has no maptbl there
 * (NAVI_MODE), maptbl_copy() does nothing and the previous packet bytes are
 * sent again. "off" (DMB, which 4.9 logs as unknown) falls back to UI.
 */
static const u8 *md_row(const struct md_props *p, int mdm)
{
	u32 m = p->mode;

	switch (mdm) {
	case MDM_BYPASS:
		return md_mdnie_bypass_table;
	case MDM_LIGHT_NOTIFICATION:
		return md_mdnie_light_notification_table;
	case MDM_ACCESSIBILITY:
		switch (p->accessibility) {
		case MD_NEGATIVE:		return md_mdnie_negative_table;
		case MD_COLOR_BLIND:		return md_mdnie_color_blind_table;
		case MD_SCREEN_CURTAIN:		return md_mdnie_screen_curtain_table;
		case MD_GRAYSCALE:		return md_mdnie_grayscale_table;
		case MD_GRAYSCALE_NEGATIVE:	return md_mdnie_grayscale_negative_table;
		default:			return md_mdnie_color_blind_hbm_table;
		}
	case MDM_COLOR_LENS:
		return md_mdnie_color_lens_table;
	case MDM_HDR:
		return md_mdnie_hdr_table[p->hdr];
	case MDM_HMD:
		return md_mdnie_hmd_table[p->hmd];
	case MDM_NIGHT:
		return md_mdnie_night_table;
	case MDM_HBM:
		return md_mdnie_hbm_table;
	case MDM_SCENARIO:
		switch (p->scenario) {
		case MD_UI:			return md_mdnie_ui_table[m];
		case MD_VIDEO_NORMAL:		return md_mdnie_video_table[m];
		case MD_CAMERA:			return md_mdnie_camera_table[m];
		case MD_NAVI:			return NULL;
		case MD_GALLERY:		return md_mdnie_gallery_table[m];
		case MD_VT:			return md_mdnie_vt_table[m];
		case MD_BROWSER:		return md_mdnie_browser_table[m];
		case MD_EBOOK:			return md_mdnie_ebook_table[m];
		case MD_EMAIL:			return md_mdnie_email_table;
		case MD_GAME_LOW:		return md_mdnie_game_low_table;
		case MD_GAME_MID:		return md_mdnie_game_mid_table;
		case MD_GAME_HIGH:		return md_mdnie_game_high_table;
		case MD_VIDEO_ENHANCER:		return md_mdnie_video_enhancer_table[m];
		case MD_VIDEO_ENHANCER_THIRD:	return md_mdnie_video_enhancer_third_table[m];
		case MD_HMD_8:			return md_mdnie_hmd_8_table;
		default:			return md_mdnie_hmd_16_table;
		}
	default:
		return md_mdnie_ui_table[m];
	}
}

static const char *md_row_name(const struct md_props *p, int mdm)
{
	switch (mdm) {
	case MDM_ACCESSIBILITY:
		return md_name(md_acc_name, ARRAY_SIZE(md_acc_name), p->accessibility);
	case MDM_SCENARIO:
		return md_name(md_scenario_name, ARRAY_SIZE(md_scenario_name), p->scenario);
	case MDM_OFF:
		return "ui (fallback)";
	default:
		return md_mode_name[mdm];
	}
}

/* ---- 4.9 colour coordinate tuning (mdnie.c) --------------------------- */

static const int md_line[2][3] = {
	{ MD_LINE_0_NUM, MD_LINE_0_DEN, MD_LINE_0_CON },
	{ MD_LINE_1_NUM, MD_LINE_1_DEN, MD_LINE_1_CON },
};

/* COLOR_OFFSET_FUNC */
static s64 md_offset(int x, int y, int i)
{
	return (s64)y * 1024 + div64_s64((s64)x * 1024 * md_line[i][0], md_line[i][1]) +
	       (s64)md_line[i][2] * 1024;
}

/* mdnie_coordinate_area(): RECOGNIZE_REGION(H_LINE, V_LINE), 0..3 = Q1..Q4 */
static int md_area(int x, int y)
{
	s64 h = md_offset(x, y, 0), v = md_offset(x, y, 1);

	return h > 0 ? (v > 0 ? 0 : 1) : (v < 0 ? 2 : 3);
}

/* mdnie_coordinate_tune_x() (k = 0) / _y() (k = 4) */
static int md_tune_axis(int x, int y, int area, int k)
{
	const int *c = &md_coef[area][k];
	s64 res = ((s64)c[0] * x + (s64)c[1] * y + ((((s64)c[2] * x + (1 << 9)) >> 10) * y) +
		   (s64)c[3] * 10000 + (1 << 9)) >> 10;

	return clamp_t(s64, res, 0, 1024);
}

/* mdnie_coordinate_tune_rgb() */
static void md_tune_rgb(int x, int y, u8 out[2][3])
{
	static const int pt[4][4] = {
		{ 5, 2, 6, 3 }, { 5, 2, 4, 1 }, { 5, 8, 4, 7 }, { 5, 8, 6, 9 },
	};
	int area = md_area(x, y), tx, ty, t, c;
	/* 4.9 does this in unsigned int (cal_*_center are u32): kept */
	u32 dx = (u32)x - MD_CAL_X_CENTER, dy = (u32)y - MD_CAL_Y_CENTER;

	if (dx * dx + dy * dy <= MD_CAL_BOUNDARY_CENTER) {
		tx = 0;
		ty = 0;
	} else {
		tx = md_tune_axis(x, y, area, 0);
		ty = md_tune_axis(x, y, area, 4);
	}
	for (t = 0; t < 2; t++) {
		for (c = 0; c < 3; c++) {
			s64 r00 = md_vtx[t][pt[area][0]][c], r01 = md_vtx[t][pt[area][1]][c];
			s64 r10 = md_vtx[t][pt[area][2]][c], r11 = md_vtx[t][pt[area][3]][c];

			out[t][c] = ((((r00 * (1024 - tx) + r10 * tx) * (1024 - ty)) +
				      ((r01 * (1024 - tx) + r11 * tx) * ty)) + (1 << 19)) >> 20;
		}
	}
}

/* lock held. Without a coordinate read: the centre point (Tune_5) */
static void md_coordinate_tune(struct dpu_mdnie *m)
{
	struct md_props *p = &m->p;
	int t;

	if (!m->coord_valid) {
		for (t = 0; t < 2; t++)
			memcpy(p->coord_wrgb[t], md_vtx[t][5], 3);
		p->wcrd_x = 0;
		p->wcrd_y = 0;
		return;
	}
	p->wcrd_x = m->info.coord[0] << 8 | m->info.coord[1];
	p->wcrd_y = m->info.coord[2] << 8 | m->info.coord[3];
	md_tune_rgb(p->wcrd_x, p->wcrd_y, p->coord_wrgb);
}

/* ---- packet build (4.9 mdnie_update() + panel_update_packet_data()) ---- */

static const u8 md_wcrd_type[MD_MODE_MAX] = {
	MD_WCRD_D65, MD_WCRD_D65, MD_WCRD_D65, MD_WCRD_ADAPTIVE, MD_WCRD_ADAPTIVE,
};

/* mdnie_update_scr_white_mode() */
static void md_update_scr_white_mode(struct md_props *p, int mdm)
{
	if (mdm == MDM_SCENARIO) {
		if (md_is_ldu_mode(p) && p->scenario != MD_EBOOK) {
			p->scr_white_mode = MD_SCR_LDU;
		} else if (p->update_sensorRGB ||
			   (p->mode == MD_AUTO &&
			    (p->scenario == MD_BROWSER || p->scenario == MD_EBOOK))) {
			p->scr_white_mode = MD_SCR_SENSOR;
			p->update_sensorRGB = false;
		} else if (p->scenario <= MD_SCENARIO_MAX && p->scenario != MD_EBOOK) {
			p->scr_white_mode = MD_SCR_COORD;
		} else {
			p->scr_white_mode = MD_SCR_NONE;
		}
	} else if (mdm == MDM_HBM) {
		p->scr_white_mode = MD_SCR_COORD;
	} else {
		p->scr_white_mode = MD_SCR_NONE;
	}
}

/* lock held */
static void md_build(struct dpu_mdnie *m)
{
	struct md_props *p = &m->p;
	int mdm = md_current_state(p);
	const u8 *row = md_row(p, mdm);
	u8 *w = &m->df[1 + MD_SCR_WR_OFS];
	int i;

	md_update_scr_white_mode(p, mdm);

	if (row) {
		memcpy(&m->df[1], row, MD_DF_LEN);
		memcpy(&m->de[1], row + MD_DF_LEN, MD_DE_LEN);
		memcpy(&m->dd[1], row + MD_DF_LEN + MD_DE_LEN, MD_DD_LEN);
	}
	/* the maptbl init callbacks that patch the DF row in place */
	if (mdm == MDM_ACCESSIBILITY && p->accessibility == MD_COLOR_BLIND)
		memcpy(&m->df[1], m->cb_df[0], MD_DF_LEN);
	else if (mdm == MDM_ACCESSIBILITY && p->accessibility == MD_COLOR_BLIND_HBM)
		memcpy(&m->df[1], m->cb_df[1], MD_DF_LEN);
	else if (mdm == MDM_NIGHT)
		memcpy(&m->df[1 + MD_SCR_CR_OFS], md_night_mode_table[p->night_level],
		       MD_NIGHT_LEN);
	else if (mdm == MDM_COLOR_LENS)
		memcpy(&m->df[1 + MD_SCR_CR_OFS],
		       md_color_lens_table[p->color_lens_color][p->color_lens_level],
		       MD_LENS_LEN);

	/* SCR white (getidx_mdnie_scr_white_maptbl() and the copy callbacks) */
	for (i = 0; i < 3; i++) {
		u8 v;

		switch (p->scr_white_mode) {
		case MD_SCR_COORD:
			p->def_wrgb[i] = p->coord_wrgb[md_wcrd_type[p->mode]][i];
			v = p->def_wrgb[i] + (p->mode == MD_AUTO ? p->def_wrgb_ofs[i] : 0);
			w[i * 2] = v;
			break;
		case MD_SCR_LDU:
			v = md_adjust_ldu_table[md_wcrd_type[p->mode]][p->ldu][i] +
			    ((p->mode == MD_AUTO && p->scenario != MD_EBOOK) ?
			     p->def_wrgb_ofs[i] : 0);
			w[i * 2] = v;
			break;
		case MD_SCR_SENSOR:
			v = p->ssr_wrgb[i];
			w[i * 2] = v;
			break;
		default:		/* update_current_scr_white() */
			v = w[i * 2];
			break;
		}
		p->cur_wrgb[i] = v;
	}

	/* getidx_trans_maptbl(): TRANS_OFF patches DD byte 16 */
	if (p->trans_mode == MD_TRANS_OFF)
		m->dd[1 + MD_TRANS_OFS] = 0x00;
	/* mdnie_enable(): trans goes back on after the first update */
	if (m->trans_restore) {
		p->trans_mode = MD_TRANS_ON;
		m->trans_restore = false;
	}

	m->e2[0] = 0xE2;
	if (p->afc_on) {
		memcpy(&m->e2[1], md_afc_on, MD_AFC_LEN);
		memcpy(&m->e2[1 + MD_AFC_ROI_OFS], p->afc_roi, MD_AFC_ROI_LEN);
		m->e2_len = 1 + MD_AFC_LEN;
	} else {
		m->e2[1] = 0x00;
		m->e2_len = 2;
	}
	pb_dbg("mdnie build: %s (%s), mode %s, scr white %s %02x %02x %02x, trans %s, afc %s\n",
	       md_mode_name[mdm], md_row_name(p, mdm),
	       md_name(md_scenario_mode_name, MD_MODE_MAX, p->mode),
	       md_scr_name[p->scr_white_mode], p->cur_wrgb[0], p->cur_wrgb[1], p->cur_wrgb[2],
	       p->trans_mode ? "on" : "off", p->afc_on ? "on" : "off");
}

/* ---- DSI packets: shapes allowed for this file ----------------------- */

static bool md_key_shape(const u8 *b, size_t len)
{
	return len == 3 && (b[0] == 0x9F || b[0] == 0xF0 || b[0] == 0xFC) &&
	       b[1] == b[2] && (b[1] == 0x5A || b[1] == 0xA5);
}

static bool md_write_allowed(const u8 *b, size_t len)
{
	if (md_key_shape(b, len))
		return true;
	switch (b[0]) {
	case 0xB0:		/* global parameter of the A1@4 / C9@1 reads */
		return len == 2 && (b[1] == 0x01 || b[1] == 0x04);
	case 0xDF:
		return len == 1 + MD_DF_LEN;
	case 0xDE:
		return len == 1 + MD_DE_LEN;
	case 0xDD:
		return len == 1 + MD_DD_LEN;
	case 0xE2:
		return (len == 2 && !b[1]) ||
		       (len == 1 + MD_AFC_LEN && !memcmp(&b[1], md_afc_on, MD_AFC_ROI_OFS));
	default:
		return false;
	}
}

static int md_tx(struct dpu_dev *d, const u8 *b, size_t len)
{
	if (!len || !md_write_allowed(b, len)) {
		pr_err(DPU_MD_PFX "write %*ph (%zu bytes) is not a 4.9 mDNIe/AFC/info packet, refused\n",
		       (int)min_t(size_t, len, 8), b, len);
		return -EPERM;
	}
	return dpu_dsim_tx(d, len == 1 ? MIPI_DSI_DCS_SHORT_WRITE :
			   (len == 2 && b[0] == 0xB0) ? MIPI_DSI_DCS_SHORT_WRITE_PARAM :
			   MIPI_DSI_DCS_LONG_WRITE, b, len);
}

static int md_read(struct dpu_dev *d, u8 reg, u8 ofs, u8 *buf, size_t len)
{
	int ret;

	switch (reg) {
	case MIPI_DCS_GET_POWER_MODE: case 0x04: case 0xA1: case 0xD6: case 0xC9:
		break;
	default:
		return -EPERM;
	}
	if (ofs) {
		u8 gp[2] = { 0xB0, ofs };

		ret = md_tx(d, gp, sizeof(gp));
		if (ret)
			return ret;
	}
	return dpu_dsim_dcs_read(d, reg, buf, len);
}

/*
 * Window held. Turn off every key in *@mask (FC, F0, 9F order: the reverse
 * of the 4.9 key-on order), each up to MD_KEYOFF_TRIES times; a bit is
 * cleared only when its key-off was sent without error. -EIO if any key
 * stays possibly on.
 */
static int md_keys_off(struct dpu_dev *d, u8 *mask)
{
	return dpu_panel_keys_off(d, mask);
}

/*
 * 4.9 crown_a3_s0_res_init_cmdtbl, the parts the sysfs nodes and the
 * coordinate tuning need. Every key that was attempted counts as possibly
 * on (a failed key on may still have arrived) and is turned off again
 * inside this window; what cannot be confirmed is left in *@keys.
 * The caller checked RDDPM first (Sol R1-S8).
 */
static int md_read_info(struct dpu_dev *d, struct md_info *in, u8 *keys)
{
	static const u8 * const on[3] = { md_key1_on, pb_key2_on, md_key3_on };
	int i, ret = 0, r;

	for (i = 0; i < 3 && !ret; i++) {
		*keys |= BIT(i);
		ret = md_tx(d, on[i], 3);
	}
	if (!ret)
		ret = md_read(d, 0xA1, 0, in->coord, sizeof(in->coord));
	if (!ret)
		ret = md_read(d, 0xA1, 4, in->date, sizeof(in->date));
	if (!ret)
		ret = md_read(d, 0xD6, 0, in->code, sizeof(in->code));
	if (!ret)
		ret = md_read(d, 0xC9, 1, in->octa, sizeof(in->octa));
	r = md_keys_off(d, keys);
	if (r && !ret)
		ret = r;
	in->ret = ret;
	return ret;
}

/*
 * 4.9 panel_set_mdnie(): MDNIE_SET_SEQ, then the AFC sequence whatever the
 * first one returned. Key 2 off is confirmed (bounded retries) after each
 * part; if it cannot be, nothing more is sent and the key stays in *@keys.
 */
static int md_send(struct dpu_dev *d, const u8 *df, const u8 *de, const u8 *dd,
		   const u8 *e2, size_t e2_len, u32 *nsent, u8 *keys)
{
	int ret, r, first;

	*keys |= MD_KEY2;
	ret = md_tx(d, pb_key2_on, 3);
	if (!ret)
		ret = md_tx(d, df, 1 + MD_DF_LEN);
	if (!ret)
		ret = md_tx(d, de, 1 + MD_DE_LEN);
	if (!ret)
		ret = md_tx(d, dd, 1 + MD_DD_LEN);
	*nsent += ret ? 1 : 4;
	r = md_keys_off(d, keys);
	(*nsent)++;
	first = ret ? ret : r;
	if (r)
		return first;		/* key 2 possibly on: no AFC part */

	*keys |= MD_KEY2;
	ret = md_tx(d, pb_key2_on, 3);
	if (!ret)
		ret = md_tx(d, e2, e2_len);
	*nsent += ret ? 1 : 2;
	r = md_keys_off(d, keys);
	(*nsent)++;
	if (!first)
		first = ret ? ret : r;
	return first;
}

/* ---- the apply work -------------------------------------------------- */

/* lock held: (re)arm the work unless stopped or suspended */
static void md_kick_locked(struct dpu_mdnie *m, unsigned long delay)
{
	if (m->stopped || m->suspended || m->failed)
		return;
	mod_delayed_work(system_freezable_wq, &m->work, delay);
}

/* lock held: a new request (sysfs store or panel event) */
static void md_request_locked(struct dpu_mdnie *m)
{
	unsigned long next = m->last_apply + msecs_to_jiffies(MD_GAP_MS);

	m->req_seq++;
	m->retries = 0;
	md_kick_locked(m, time_before(jiffies, next) ? next - jiffies : 0);
}

static void md_selftest_line(struct dpu_mdnie *m, const char *stage, int err)
{
	struct md_props *p = &m->p;

	if (m->selftest_done)
		return;
	m->selftest_done = true;
	if (stage)
		pr_err("hw2 selftest: display FAIL stage=%s err=%d\n", stage, err);
	else
		pr_info("hw2 selftest: display PASS mdnie applied (%s, %s), id %02x%02x%02x, coord %d,%d%s, white %02x %02x %02x, lcd+mdnie sysfs up\n",
			md_name(md_scenario_name, ARRAY_SIZE(md_scenario_name), p->scenario),
			md_name(md_scenario_mode_name, MD_MODE_MAX, p->mode),
			m->info.id[0], m->info.id[1], m->info.id[2], p->wcrd_x, p->wcrd_y,
			m->coord_valid ? "" : " (not read: centre point)",
			p->cur_wrgb[0], p->cur_wrgb[1], p->cur_wrgb[2]);
}

/* after each window: count windows with a key still possibly on */
static void md_keys_account(struct dpu_mdnie *m, u8 keys)
{
	mutex_lock(&m->lock);
	if (!keys) {
		m->keyoff_fail = 0;
	} else if (++m->keyoff_fail >= MD_KEYOFF_MAX && !m->failed) {
		/*
		 * Display-safe failure state: no more mDNIe commands; the other
		 * command paths are refused by dpu_cmd_window_begin() until the
		 * recovery's reset pulse clears the keys.
		 */
		m->failed = true;
		pr_crit(DPU_MD_PFX "level key(s) %#x possibly still on after %u windows: mDNIe stopped until a panel reset clears them\n",
			keys, m->keyoff_fail);
	}
	mutex_unlock(&m->lock);
}

static void md_work(struct work_struct *work)
{
	struct dpu_mdnie *m = container_of(to_delayed_work(work), struct dpu_mdnie, work);
	struct dpu_dev *d = m->d;
	u8 df[1 + MD_DF_LEN], de[1 + MD_DE_LEN], dd[1 + MD_DD_LEN], e2[1 + MD_AFC_LEN];
	struct md_info in = { .ret_id = -ENODATA, .ret = -ENODATA };
	const char *stage = NULL;
	bool read_info, read_id, retune = false;
	size_t e2_len;
	u32 trig = 0, seq, nsent = 0, us = 0;
	u8 pm = 0, keys;
	ktime_t t0;
	int ret;

	if (READ_ONCE(d->stopping))
		return;
	mutex_lock(&m->lock);
	if (m->stopped || m->suspended || m->failed ||
	    (m->done_seq == m->req_seq && !READ_ONCE(d->panel_keys_left))) {
		mutex_unlock(&m->lock);
		return;
	}
	/* Sol hw2 R3-S1: nothing before the boot panel recovery has ended */
	if (READ_ONCE(d->pr_armed) && !READ_ONCE(d->pr_boot_finished)) {
		md_kick_locked(m, msecs_to_jiffies(1000));
		mutex_unlock(&m->lock);
		return;
	}
	/*
	 * integration-12 (sleep-2): nothing while the screen is off, not a
	 * failure (no retry used, no FAIL line): the request stays pending and
	 * the screen on's DPU_MDNIE_EV_PANEL_RESET sends it.
	 */
	if (dpu_power_off_now(d)) {
		mutex_unlock(&m->lock);
		return;
	}
	keys = 0;
	read_info = m->info.ret && m->info_tries < MD_INFO_TRIES;
	read_id = m->info.ret_id != 0;		/* until it was read once */
	mutex_unlock(&m->lock);

	mutex_lock(&d->panel_lock);	/* not inside the recovery / ALPM cycle */
	ret = dpu_cmd_window_begin(d, &trig);	/* turns outstanding keys off first */
	if (ret == -EAGAIN) {
		/* int12: the screen went off meanwhile (sleep-2): pending, as above */
		mutex_unlock(&d->panel_lock);
		return;
	}
	if (ret) {
		keys = d->panel_keys_left;
		mutex_unlock(&d->panel_lock);
		stage = keys ? "keyoff" : "window";
		md_keys_account(m, keys);
		goto fail;
	}
	t0 = ktime_get();
	ret = dpu_dsim_check(d);
	if (ret) {
		stage = "dsim";
		goto end;
	}
	dpu_dsim_clear_status(d);

	/*
	 * Sol R1-S8: never write anything (key on, global parameter, mDNIe)
	 * to a panel that is not in normal display: RDDPM (a plain read) is
	 * checked before any keyed sequence.
	 */
	ret = md_read(d, MIPI_DCS_GET_POWER_MODE, 0, &pm, 1);
	if (!ret && (pm & 0x7c) != 0x1c)
		ret = -EIO;
	if (ret) {
		stage = "rddpm";
		goto end;
	}
	if (read_id)
		in.ret_id = md_read(d, 0x04, 0, in.id, sizeof(in.id));
	if (read_info && md_read_info(d, &in, &keys) && keys) {
		ret = -EIO;
		stage = "keyoff";
		goto end;
	}

	mutex_lock(&m->lock);
	if (read_id) {
		m->info.ret_id = in.ret_id;
		if (!in.ret_id)
			memcpy(m->info.id, in.id, sizeof(in.id));
	}
	if (read_info) {
		m->info_tries++;
		if (!in.ret) {
			memcpy(m->info.coord, in.coord, sizeof(in.coord));
			memcpy(m->info.date, in.date, sizeof(in.date));
			memcpy(m->info.code, in.code, sizeof(in.code));
			memcpy(m->info.octa, in.octa, sizeof(in.octa));
			m->info.ret = 0;
			if (!m->coord_valid) {
				/* mdnie_coordinate_changed(): tune, re-init the white maptbls */
				m->coord_valid = true;
				md_coordinate_tune(m);
				retune = true;
				m->built_seq = m->req_seq - 1;	/* rebuild with the new white */
			}
		}
	}
	/* a panel that is not the one the tables are for gets no write */
	if (d->pb_has_id && (m->info.ret_id || memcmp(m->info.id, d->pb_id, 3))) {
		mutex_unlock(&m->lock);
		ret = m->info.ret_id ? m->info.ret_id : -ENODEV;
		stage = "id";
		goto end;
	}
	if (m->built_seq != m->req_seq) {
		md_build(m);
		m->built_seq = m->req_seq;
	}
	seq = m->built_seq;
	memcpy(df, m->df, sizeof(df));
	memcpy(de, m->de, sizeof(de));
	memcpy(dd, m->dd, sizeof(dd));
	memcpy(e2, m->e2, m->e2_len);
	e2_len = m->e2_len;
	mutex_unlock(&m->lock);

	ret = md_send(d, df, de, dd, e2, e2_len, &nsent, &keys);
	if (ret)
		stage = keys ? "keyoff" : "send";
end:
	us = ktime_us_delta(ktime_get(), t0);
	/* published under panel_lock: every other command path sees them */
	d->panel_keys_left |= keys;
	keys = d->panel_keys_left;
	dpu_cmd_window_end(d, trig);
	mutex_unlock(&d->panel_lock);
	md_keys_account(m, keys);

	if (read_id && in.ret_id)
		pr_err(DPU_MD_PFX "panel id read failed: %d\n", in.ret_id);
	if (read_info) {
		if (in.ret)
			pr_err(DPU_MD_PFX "panel information read failed: A1/D6/C9 %d (try %u of %u)\n",
			       in.ret, m->info_tries, MD_INFO_TRIES);
		else
			pr_info(DPU_MD_PFX "panel id %*ph, coordinate %u,%u, date %*ph, code %*ph%s\n",
				3, in.id, in.coord[0] << 8 | in.coord[1],
				in.coord[2] << 8 | in.coord[3], 7, in.date, 5, in.code,
				retune ? ", white re-tuned" : "");
		if (retune && (m->p.wcrd_x < MD_MIN_WCRD_X || m->p.wcrd_x > MD_MAX_WCRD_X ||
			       m->p.wcrd_y < MD_MIN_WCRD_Y || m->p.wcrd_y > MD_MAX_WCRD_Y))
			pr_warn(DPU_MD_PFX "need to check coord_x:%d coord_y:%d (4.9 warning)\n",
				m->p.wcrd_x, m->p.wcrd_y);
	}
	if (stage)
		goto fail;

	mutex_lock(&m->lock);
	m->done_seq = seq;
	m->napplied++;
	m->retries = 0;
	m->last_apply = jiffies;
	if (crownlte_loglimit(&md_ll_apply))
		pr_info(DPU_MD_PFX "applied #%u: %u packets, window %u us, RDDPM %#04x, white %02x %02x %02x\n",
			m->napplied, nsent, us, pm, m->p.cur_wrgb[0], m->p.cur_wrgb[1],
			m->p.cur_wrgb[2]);
	md_selftest_line(m, NULL, 0);
	if (m->req_seq != m->done_seq)		/* changed meanwhile */
		md_kick_locked(m, msecs_to_jiffies(MD_GAP_MS));
	mutex_unlock(&m->lock);
	return;

fail:
	mutex_lock(&m->lock);
	m->nfail++;
	m->last_apply = jiffies;
	if (m->failed) {
		md_selftest_line(m, stage, ret);
	} else if (READ_ONCE(d->panel_keys_left)) {
		/* key-off pending: retried at the backoff, bounded by MD_KEYOFF_MAX */
		pr_err(DPU_MD_PFX "key-off not confirmed (keys %#x, %u/%u), retry in %u ms\n",
		       READ_ONCE(d->panel_keys_left), m->keyoff_fail, MD_KEYOFF_MAX,
		       MD_RETRY_MS << min(m->keyoff_fail, 4U));
		md_kick_locked(m, msecs_to_jiffies(MD_RETRY_MS << min(m->keyoff_fail, 4U)));
	} else if (m->retries < MD_RETRY_MAX) {
		u32 delay = MD_RETRY_MS << m->retries;

		m->retries++;
		pr_err(DPU_MD_PFX "apply failed at %s: %d (RDDPM %#04x, %u packets), retry %u/%u in %u ms\n",
		       stage, ret, pm, nsent, m->retries, MD_RETRY_MAX, delay);
		md_kick_locked(m, msecs_to_jiffies(delay));
	} else {
		pr_err(DPU_MD_PFX "apply failed at %s: %d (RDDPM %#04x, %u packets), giving up until the next change\n",
		       stage, ret, pm, nsent);
		md_selftest_line(m, stage, ret);
	}
	mutex_unlock(&m->lock);
}

/* ---- events from the panel paths ------------------------------------- */

void dpu_panel_mdnie_event(struct dpu_dev *d, enum dpu_mdnie_event ev)
{
	struct dpu_mdnie *m = d->md;

	if (!m)
		return;
	mutex_lock(&m->lock);
	switch (ev) {
	case DPU_MDNIE_EV_PANEL_RESET:
		/*
		 * The failure state ends only when no level key is outstanding
		 * any more (the recovery's reset pulse clears them; called with
		 * panel_lock held by the recovery).
		 */
		if (!READ_ONCE(d->panel_keys_left)) {
			if (m->failed)
				pr_info(DPU_MD_PFX "panel reset: no level key outstanding, mDNIe resumes\n");
			m->keyoff_fail = 0;
			m->failed = false;
		}
		/* 4.9 mdnie_disable() + mdnie_enable() around a panel power cycle */
		m->p.update_sensorRGB = false;
		m->p.light_notification = 0;
		m->p.trans_mode = m->p.hbm ? MD_TRANS_ON : MD_TRANS_OFF;
		m->trans_restore = true;
		break;
	case DPU_MDNIE_EV_UNBLANK:
		/* 4.9 fb_notifier_callback(FB_BLANK_UNBLANK) */
		m->p.light_notification = 0;
		if (m->p.hbm)
			m->p.trans_mode = MD_TRANS_ON;
		break;
	case DPU_MDNIE_EV_REFRESH:
	default:
		break;
	}
	md_request_locked(m);
	mutex_unlock(&m->lock);
}

static int md_pm_notify(struct notifier_block *nb, unsigned long ev, void *unused)
{
	struct dpu_mdnie *m = container_of(nb, struct dpu_mdnie, pm_nb);

	switch (ev) {
	case PM_SUSPEND_PREPARE:
	case PM_HIBERNATION_PREPARE:
	case PM_RESTORE_PREPARE:
		mutex_lock(&m->lock);
		m->suspended = true;
		mutex_unlock(&m->lock);
		/* a running apply finishes (bounded); nothing is queued after */
		cancel_delayed_work_sync(&m->work);
		break;
	case PM_POST_SUSPEND:
	case PM_POST_HIBERNATION:
	case PM_POST_RESTORE:
		mutex_lock(&m->lock);
		m->suspended = false;
		/* resend the state: the panel must show it whatever happened meanwhile */
		md_request_locked(m);
		mutex_unlock(&m->lock);
		break;
	}
	return NOTIFY_DONE;
}

/* ---- class mdnie: the 4.9 attributes --------------------------------- */

#define MD_STORE_LOG(dev, fmt, ...) do {				\
	if (crownlte_loglimit(&md_ll_store))				\
		dev_info(dev, fmt, ##__VA_ARGS__);			\
	else								\
		dev_dbg(dev, fmt, ##__VA_ARGS__);			\
} while (0)

/* apply a change: field update under the lock, then one queued apply */
#define MD_SET(m, stmt) do {						\
	mutex_lock(&(m)->lock);						\
	stmt;								\
	md_request_locked(m);						\
	mutex_unlock(&(m)->lock);					\
} while (0)

static ssize_t md_show_u32(struct device *dev, char *buf, const u32 *v)
{
	struct dpu_mdnie *m = dev_get_drvdata(dev);
	u32 val;

	mutex_lock(&m->lock);
	val = *v;
	mutex_unlock(&m->lock);
	return sysfs_emit(buf, "%d\n", val);
}

static ssize_t mode_show(struct device *dev, struct device_attribute *a, char *buf)
{
	return md_show_u32(dev, buf, &((struct dpu_mdnie *)dev_get_drvdata(dev))->p.mode);
}

static ssize_t mode_store(struct device *dev, struct device_attribute *a,
			  const char *buf, size_t count)
{
	struct dpu_mdnie *m = dev_get_drvdata(dev);
	unsigned int v;
	int ret = kstrtouint(buf, 0, &v);

	if (ret)
		return ret;
	MD_STORE_LOG(dev, "mode_store: value=%u\n", v);
	if (v >= MD_MODE_MAX)
		return -EINVAL;
	MD_SET(m, m->p.mode = v);
	return count;
}

static ssize_t scenario_show(struct device *dev, struct device_attribute *a, char *buf)
{
	return md_show_u32(dev, buf, &((struct dpu_mdnie *)dev_get_drvdata(dev))->p.scenario);
}

static ssize_t scenario_store(struct device *dev, struct device_attribute *a,
			      const char *buf, size_t count)
{
	struct dpu_mdnie *m = dev_get_drvdata(dev);
	unsigned int v;
	int ret = kstrtouint(buf, 0, &v);

	if (ret)
		return ret;
	MD_STORE_LOG(dev, "scenario_store: value=%u\n", v);
	/* SCENARIO_IS_VALID() */
	if (v != MD_DMB_NORMAL &&
	    !(v < MD_SCENARIO_MAX && !(v > MD_VIDEO_NORMAL && v < MD_CAMERA))) {
		dev_err(dev, "invalid scenario %u\n", v);
		return -EINVAL;
	}
	MD_SET(m, m->p.scenario = v);
	return count;
}

static ssize_t accessibility_show(struct device *dev, struct device_attribute *a, char *buf)
{
	return md_show_u32(dev, buf,
			   &((struct dpu_mdnie *)dev_get_drvdata(dev))->p.accessibility);
}

static ssize_t accessibility_store(struct device *dev, struct device_attribute *a,
				   const char *buf, size_t count)
{
	struct dpu_mdnie *m = dev_get_drvdata(dev);
	unsigned int s[12] = { 0 };
	int i, v = 0, n;

	n = sscanf(buf, "%d %x %x %x %x %x %x %x %x %x %x %x %x", &v, &s[0], &s[1], &s[2],
		   &s[3], &s[4], &s[5], &s[6], &s[7], &s[8], &s[9], &s[10], &s[11]);
	MD_STORE_LOG(dev, "accessibility_store: value %d, cnt %d\n", v, n);
	if (n <= 0 || n > (int)ARRAY_SIZE(s) + 1 || (n - 1) > MD_SCR_LEN / 2)
		return -EINVAL;
	if (v < 0 || v >= MD_ACC_MAX) {
		dev_warn(dev, "unknown accessibility %d\n", v);
		return -EINVAL;
	}
	mutex_lock(&m->lock);
	m->p.accessibility = v;
	if (n > 1 && (v == MD_COLOR_BLIND || v == MD_COLOR_BLIND_HBM)) {
		for (i = 0; i < n - 1; i++) {
			m->p.scr[i * 2 + 0] = s[i] & 0xff;
			m->p.scr[i * 2 + 1] = (s[i] >> 8) & 0xff;
		}
		m->p.sz_scr = (n - 1) * 2;
		/* init_color_blind_table(): patches that table's DF row for good */
		memcpy(&m->cb_df[v == MD_COLOR_BLIND ? 0 : 1][MD_SCR_CR_OFS], m->p.scr,
		       m->p.sz_scr);
	}
	md_request_locked(m);
	mutex_unlock(&m->lock);
	return count;
}

static ssize_t bypass_show(struct device *dev, struct device_attribute *a, char *buf)
{
	return md_show_u32(dev, buf, &((struct dpu_mdnie *)dev_get_drvdata(dev))->p.bypass);
}

static ssize_t bypass_store(struct device *dev, struct device_attribute *a,
			    const char *buf, size_t count)
{
	struct dpu_mdnie *m = dev_get_drvdata(dev);
	unsigned int v;
	int ret = kstrtouint(buf, 0, &v);

	if (ret)
		return ret;
	MD_STORE_LOG(dev, "bypass_store: value=%u\n", v);
	/* >= BYPASS_MAX means off, anything else non-zero on */
	MD_SET(m, m->p.bypass = (v == 1));
	return count;
}

static ssize_t lux_show(struct device *dev, struct device_attribute *a, char *buf)
{
	return md_show_u32(dev, buf, &((struct dpu_mdnie *)dev_get_drvdata(dev))->p.hbm);
}

static ssize_t lux_store(struct device *dev, struct device_attribute *a,
			 const char *buf, size_t count)
{
	struct dpu_mdnie *m = dev_get_drvdata(dev);
	int v, ret = kstrtoint(buf, 0, &v);

	if (ret)
		return ret;
	MD_STORE_LOG(dev, "lux_store: %d\n", v);
	MD_SET(m, m->p.hbm = v < 40000 ? 0 : 1);
	return count;
}

static ssize_t mdnie_show(struct device *dev, struct device_attribute *a, char *buf)
{
	struct dpu_mdnie *m = dev_get_drvdata(dev);
	struct md_props *p = &m->p;
	int mdm, len = 0;
	u32 i;

	mutex_lock(&m->lock);
	mdm = md_current_state(p);
	len += sysfs_emit_at(buf, len, "mdnie %s-mode, maptbl %s\n", md_mode_name[mdm],
			     md_row(p, mdm) ? md_row_name(p, mdm) : "(none: previous bytes)");
	len += sysfs_emit_at(buf, len, "accessibility %s(%d), hdr %d, hmd %d, hbm %d\n",
			     md_name(md_acc_name, MD_ACC_MAX, p->accessibility), p->accessibility,
			     p->hdr, p->hmd, p->hbm);
	len += sysfs_emit_at(buf, len, "scenario %s(%d), mode %s(%d)\n",
			     md_name(md_scenario_name, ARRAY_SIZE(md_scenario_name), p->scenario),
			     p->scenario, md_name(md_scenario_mode_name, MD_MODE_MAX, p->mode),
			     p->mode);
	len += sysfs_emit_at(buf, len, "scr_white_mode %s\n", md_scr_name[p->scr_white_mode]);
	len += sysfs_emit_at(buf, len, "mdnie_ldu %d, coord x %d, y %d area Q%d\n", p->ldu,
			     p->wcrd_x, p->wcrd_y, md_area(p->wcrd_x, p->wcrd_y) + 1);
	for (i = 0; i < 2; i++)
		len += sysfs_emit_at(buf, len,
				     "coord_wrgb[%s] r:%d(%02X) g:%d(%02X) b:%d(%02X)\n",
				     i ? "d65" : "adpt", p->coord_wrgb[i][0], p->coord_wrgb[i][0],
				     p->coord_wrgb[i][1], p->coord_wrgb[i][1], p->coord_wrgb[i][2],
				     p->coord_wrgb[i][2]);
	len += sysfs_emit_at(buf, len, "cur_wrgb r:%d(%02X) g:%d(%02X) b:%d(%02X)\n",
			     p->cur_wrgb[0], p->cur_wrgb[0], p->cur_wrgb[1], p->cur_wrgb[1],
			     p->cur_wrgb[2], p->cur_wrgb[2]);
	len += sysfs_emit_at(buf, len, "ssr_wrgb r:%d(%02X) g:%d(%02X) b:%d(%02X)\n",
			     p->ssr_wrgb[0], p->ssr_wrgb[0], p->ssr_wrgb[1], p->ssr_wrgb[1],
			     p->ssr_wrgb[2], p->ssr_wrgb[2]);
	len += sysfs_emit_at(buf, len,
			     "def_wrgb r:%d(%02X) g:%d(%02X) b:%d(%02X) offset r:%d g:%d b:%d\n",
			     p->def_wrgb[0], p->def_wrgb[0], p->def_wrgb[1], p->def_wrgb[1],
			     p->def_wrgb[2], p->def_wrgb[2], p->def_wrgb_ofs[0],
			     p->def_wrgb_ofs[1], p->def_wrgb_ofs[2]);
	len += sysfs_emit_at(buf, len, "scr : ");
	if (p->sz_scr)
		for (i = 0; i < p->sz_scr; i++)
			len += sysfs_emit_at(buf, len, "%02x ", p->scr[i]);
	else
		len += sysfs_emit_at(buf, len, "none");
	len += sysfs_emit_at(buf, len, "\n");
	len += sysfs_emit_at(buf, len, "night_mode %s, level %d\n", p->night ? "on" : "off",
			     p->night_level);
	/* 6.12 additions after the 4.9 lines */
	len += sysfs_emit_at(buf, len,
			     "applied %u (requests %u, done %u), failures %u, retries %u, trans %s, afc %s\n",
			     m->napplied, m->req_seq, m->done_seq, m->nfail, m->retries,
			     p->trans_mode ? "on" : "off", p->afc_on ? "on" : "off");
	mutex_unlock(&m->lock);
	return len;
}

static ssize_t sensorRGB_show(struct device *dev, struct device_attribute *a, char *buf)
{
	struct dpu_mdnie *m = dev_get_drvdata(dev);
	u8 c[3];

	mutex_lock(&m->lock);
	memcpy(c, m->p.cur_wrgb, 3);
	mutex_unlock(&m->lock);
	return sysfs_emit(buf, "%d %d %d\n", c[0], c[1], c[2]);
}

static ssize_t sensorRGB_store(struct device *dev, struct device_attribute *a,
			       const char *buf, size_t count)
{
	struct dpu_mdnie *m = dev_get_drvdata(dev);
	int r, g, b;

	if (sscanf(buf, "%d %d %d", &r, &g, &b) != 3)
		return -EINVAL;
	MD_STORE_LOG(dev, "sensorRGB_store: white_r %d, white_g %d, white_b %d\n", r, g, b);
	if (r < 0 || r > 255 || g < 0 || g > 255 || b < 0 || b > 255)
		return -EINVAL;
	mutex_lock(&m->lock);
	m->p.ssr_wrgb[0] = r;
	m->p.ssr_wrgb[1] = g;
	m->p.ssr_wrgb[2] = b;
	m->p.update_sensorRGB = true;
	md_request_locked(m);
	mutex_unlock(&m->lock);
	return count;
}

static ssize_t whiteRGB_show(struct device *dev, struct device_attribute *a, char *buf)
{
	struct dpu_mdnie *m = dev_get_drvdata(dev);
	s8 o[3];

	mutex_lock(&m->lock);
	memcpy(o, m->p.def_wrgb_ofs, 3);
	mutex_unlock(&m->lock);
	return sysfs_emit(buf, "%d %d %d\n", o[0], o[1], o[2]);
}

static ssize_t whiteRGB_store(struct device *dev, struct device_attribute *a,
			      const char *buf, size_t count)
{
	struct dpu_mdnie *m = dev_get_drvdata(dev);
	int r = 0, g = 0, b = 0, n = sscanf(buf, "%d %d %d", &r, &g, &b);

	if (n < 0)
		return n;
	/* 4.9: missing values count as 0 */
	if (r < MD_MIN_WRGB_OFS || r > 0 || g < MD_MIN_WRGB_OFS || g > 0 ||
	    b < MD_MIN_WRGB_OFS || b > 0) {
		dev_err(dev, "whiteRGB: invalid offset %d %d %d\n", r, g, b);
		return -EINVAL;
	}
	MD_STORE_LOG(dev, "whiteRGB_store: wr_offset %d, wg_offset %d, wb_offset %d\n", r, g, b);
	mutex_lock(&m->lock);
	m->p.def_wrgb_ofs[0] = r;
	m->p.def_wrgb_ofs[1] = g;
	m->p.def_wrgb_ofs[2] = b;
	md_request_locked(m);
	mutex_unlock(&m->lock);
	return count;
}

static ssize_t night_mode_show(struct device *dev, struct device_attribute *a, char *buf)
{
	struct dpu_mdnie *m = dev_get_drvdata(dev);
	u32 on, lvl;

	mutex_lock(&m->lock);
	on = m->p.night;
	lvl = m->p.night_level;
	mutex_unlock(&m->lock);
	return sysfs_emit(buf, "%d %d\n", on, lvl);
}

static ssize_t night_mode_store(struct device *dev, struct device_attribute *a,
				const char *buf, size_t count)
{
	struct dpu_mdnie *m = dev_get_drvdata(dev);
	int en = 0, lvl = 0, n = sscanf(buf, "%d %d", &en, &lvl);

	MD_STORE_LOG(dev, "night_mode_store: night_mode %s level %d\n", en ? "on" : "off", lvl);
	if (n < 0)
		return n;
	if (lvl < 0 || lvl >= MD_NIGHT_LEVEL_MAX)
		return -EINVAL;
	MD_SET(m, (m->p.night = !!en, m->p.night_level = lvl));
	return count;
}

static ssize_t color_lens_show(struct device *dev, struct device_attribute *a, char *buf)
{
	struct dpu_mdnie *m = dev_get_drvdata(dev);
	u32 v[3];

	mutex_lock(&m->lock);
	v[0] = m->p.color_lens;
	v[1] = m->p.color_lens_color;
	v[2] = m->p.color_lens_level;
	mutex_unlock(&m->lock);
	return sysfs_emit(buf, "%d %d %d\n", v[0], v[1], v[2]);
}

static ssize_t color_lens_store(struct device *dev, struct device_attribute *a,
				const char *buf, size_t count)
{
	struct dpu_mdnie *m = dev_get_drvdata(dev);
	int en = 0, color = 0, lvl = 0, n = sscanf(buf, "%d %d %d", &en, &color, &lvl);

	MD_STORE_LOG(dev, "color_lens_store: color_lens_mode %s color %d level %d\n",
		     en ? "on" : "off", color, lvl);
	if (n < 0)
		return n;
	if (color < 0 || color >= MD_LENS_COLOR_MAX || lvl < 0 || lvl >= MD_LENS_LEVEL_MAX)
		return -EINVAL;
	MD_SET(m, (m->p.color_lens = !!en, m->p.color_lens_color = color,
		   m->p.color_lens_level = lvl));
	return count;
}

static ssize_t hdr_show(struct device *dev, struct device_attribute *a, char *buf)
{
	return md_show_u32(dev, buf, &((struct dpu_mdnie *)dev_get_drvdata(dev))->p.hdr);
}

static ssize_t hdr_store(struct device *dev, struct device_attribute *a,
			 const char *buf, size_t count)
{
	struct dpu_mdnie *m = dev_get_drvdata(dev);
	unsigned int v;
	int ret = kstrtouint(buf, 0, &v);

	if (ret)
		return ret;
	MD_STORE_LOG(dev, "hdr_store: value=%u\n", v);
	if (v >= MD_HDR_MAX)
		return -EINVAL;
	MD_SET(m, m->p.hdr = v);
	return count;
}

static ssize_t light_notification_show(struct device *dev, struct device_attribute *a,
				       char *buf)
{
	return md_show_u32(dev, buf,
			   &((struct dpu_mdnie *)dev_get_drvdata(dev))->p.light_notification);
}

static ssize_t light_notification_store(struct device *dev, struct device_attribute *a,
					const char *buf, size_t count)
{
	struct dpu_mdnie *m = dev_get_drvdata(dev);
	unsigned int v;
	int ret = kstrtouint(buf, 0, &v);

	if (ret)
		return ret;
	MD_STORE_LOG(dev, "light_notification_store: value=%u\n", v);
	if (v >= 2)
		return -EINVAL;
	MD_SET(m, m->p.light_notification = v);
	return count;
}

static ssize_t mdnie_ldu_show(struct device *dev, struct device_attribute *a, char *buf)
{
	return sensorRGB_show(dev, a, buf);	/* 4.9 prints cur_wrgb here too */
}

static ssize_t mdnie_ldu_store(struct device *dev, struct device_attribute *a,
			       const char *buf, size_t count)
{
	struct dpu_mdnie *m = dev_get_drvdata(dev);
	int v, ret = kstrtoint(buf, 10, &v);

	if (ret)
		return ret;
	MD_STORE_LOG(dev, "mdnie_ldu_store: value=%d\n", v);
	if (v < 0 || v >= MD_LDU_MAX)
		return -EINVAL;
	MD_SET(m, m->p.ldu = v);
	return count;
}

static ssize_t hmt_color_temperature_show(struct device *dev, struct device_attribute *a,
					  char *buf)
{
	struct dpu_mdnie *m = dev_get_drvdata(dev);
	u32 v;

	mutex_lock(&m->lock);
	v = m->p.hmd;
	mutex_unlock(&m->lock);
	return sysfs_emit(buf, "hmd_mode: %d\n", v);
}

static ssize_t hmt_color_temperature_store(struct device *dev, struct device_attribute *a,
					   const char *buf, size_t count)
{
	struct dpu_mdnie *m = dev_get_drvdata(dev);
	unsigned int v;
	int ret = kstrtouint(buf, 0, &v);

	if (ret)
		return ret;
	if (v >= MD_HMD_MAX)
		return -EINVAL;
	mutex_lock(&m->lock);
	if (v != m->p.hmd) {
		m->p.hmd = v;
		md_request_locked(m);
	}
	mutex_unlock(&m->lock);
	return count;
}

static ssize_t afc_show(struct device *dev, struct device_attribute *a, char *buf)
{
	struct dpu_mdnie *m = dev_get_drvdata(dev);
	int len, i;

	mutex_lock(&m->lock);
	len = sysfs_emit(buf, "%d", m->p.afc_on);
	for (i = 0; i < MD_AFC_ROI_LEN; i++)
		len += sysfs_emit_at(buf, len, " %d", m->p.afc_roi[i]);
	mutex_unlock(&m->lock);
	len += sysfs_emit_at(buf, len, "\n");
	return len;
}

static ssize_t afc_store(struct device *dev, struct device_attribute *a,
			 const char *buf, size_t count)
{
	struct dpu_mdnie *m = dev_get_drvdata(dev);
	unsigned int s[MD_AFC_ROI_LEN] = { 0 };
	int v = 0, n, i;

	n = sscanf(buf, "%i %i %i %i %i %i %i %i %i %i %i %i %i", &v, &s[0], &s[1], &s[2],
		   &s[3], &s[4], &s[5], &s[6], &s[7], &s[8], &s[9], &s[10], &s[11]);
	MD_STORE_LOG(dev, "afc_store: value: %d, cnt: %d\n", v, n);
	if (n != 1 && n != MD_AFC_ROI_LEN + 1)
		return -EINVAL;
	mutex_lock(&m->lock);
	m->p.afc_on = !!v;
	for (i = 0; i < MD_AFC_ROI_LEN; i++)
		m->p.afc_roi[i] = s[i] & 0xff;
	md_request_locked(m);
	mutex_unlock(&m->lock);
	return count;
}

static struct device_attribute md_attrs[] = {
	__ATTR(mode, 0664, mode_show, mode_store),
	__ATTR(scenario, 0664, scenario_show, scenario_store),
	__ATTR(accessibility, 0664, accessibility_show, accessibility_store),
	__ATTR(bypass, 0664, bypass_show, bypass_store),
	__ATTR(lux, 0664, lux_show, lux_store),
	__ATTR(mdnie, 0444, mdnie_show, NULL),
	__ATTR(sensorRGB, 0664, sensorRGB_show, sensorRGB_store),
	__ATTR(whiteRGB, 0664, whiteRGB_show, whiteRGB_store),
	__ATTR(night_mode, 0664, night_mode_show, night_mode_store),
	__ATTR(color_lens, 0664, color_lens_show, color_lens_store),
	__ATTR(hdr, 0664, hdr_show, hdr_store),
	__ATTR(light_notification, 0664, light_notification_show, light_notification_store),
	__ATTR(mdnie_ldu, 0664, mdnie_ldu_show, mdnie_ldu_store),
	__ATTR(hmt_color_temperature, 0664, hmt_color_temperature_show,
	       hmt_color_temperature_store),
	__ATTR(afc, 0664, afc_show, afc_store),
};

static struct attribute *md_attr_ptrs[ARRAY_SIZE(md_attrs) + 1];
static const struct attribute_group md_group = { .attrs = md_attr_ptrs };
static const struct attribute_group *md_groups[] = { &md_group, NULL };

static const struct class md_class = { .name = "mdnie" };

/* ---- class lcd "panel": the 4.9 read-only information nodes ---------- */

/* a copy of the information; its ret is -ENODATA until it was read */
static int md_info_get(struct dpu_mdnie *m, struct md_info *in)
{
	mutex_lock(&m->lock);
	*in = m->info;
	mutex_unlock(&m->lock);
	return in->ret;
}

/* panel_data->id: SBoot's lcdtype on 4.9, here DT samsung,panel-id (else the read) */
static int md_panel_id(struct dpu_mdnie *m, u8 id[3])
{
	struct md_info in;

	if (m->d->pb_has_id) {
		memcpy(id, m->d->pb_id, 3);
		return 0;
	}
	md_info_get(m, &in);
	if (in.ret_id)
		return in.ret_id;
	memcpy(id, in.id, 3);
	return 0;
}

static ssize_t lcd_type_show(struct device *dev, struct device_attribute *a, char *buf)
{
	u8 id[3];
	int ret = md_panel_id(dev_get_drvdata(dev), id);

	return ret ? ret : sysfs_emit(buf, "SDC_%02X%02X%02X\n", id[0], id[1], id[2]);
}

static ssize_t window_type_show(struct device *dev, struct device_attribute *a, char *buf)
{
	u8 id[3];
	int ret = md_panel_id(dev_get_drvdata(dev), id);

	return ret ? ret : sysfs_emit(buf, "%02x %02x %02x\n", id[0], id[1], id[2]);
}

static ssize_t manufacture_code_show(struct device *dev, struct device_attribute *a,
				     char *buf)
{
	struct md_info in;
	int ret = md_info_get(dev_get_drvdata(dev), &in);

	return ret ? ret : sysfs_emit(buf, "%02X%02X%02X%02X%02X\n", in.code[0], in.code[1],
				      in.code[2], in.code[3], in.code[4]);
}

static ssize_t SVC_OCTA_DDI_CHIPID_show(struct device *dev, struct device_attribute *a,
					char *buf)
{
	return manufacture_code_show(dev, a, buf);
}

static ssize_t cell_id_show(struct device *dev, struct device_attribute *a, char *buf)
{
	struct md_info in;
	int ret = md_info_get(dev_get_drvdata(dev), &in);

	if (ret)
		return ret;
	return sysfs_emit(buf, "%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X\n", in.date[0],
			  in.date[1], in.date[2], in.date[3], in.date[4], in.date[5], in.date[6],
			  in.coord[0], in.coord[1], in.coord[2], in.coord[3]);
}

static ssize_t SVC_OCTA_show(struct device *dev, struct device_attribute *a, char *buf)
{
	return cell_id_show(dev, a, buf);
}

static ssize_t octa_id_show(struct device *dev, struct device_attribute *a, char *buf)
{
	struct md_info in;
	int i, len, ret = md_info_get(dev_get_drvdata(dev), &in);
	char cell[17];
	bool cell_ok = true;

	if (ret)
		return ret;
	for (i = 0; i < 16; i++) {
		cell[i] = isalnum(in.octa[i + 4]) ? in.octa[i + 4] : '\0';
		if (!cell[i]) {
			cell_ok = false;
			break;
		}
	}
	cell[16] = '\0';
	len = sysfs_emit(buf, "%d%d%d%02x%02x", (in.octa[0] >> 4) & 0x0f, in.octa[0] & 0x0f,
			 in.octa[1] & 0x0f, in.octa[2], in.octa[3]);
	if (cell_ok)
		len += sysfs_emit_at(buf, len, "%s", cell);
	len += sysfs_emit_at(buf, len, "\n");
	return len;
}

static ssize_t SVC_OCTA_CHIPID_show(struct device *dev, struct device_attribute *a,
				    char *buf)
{
	return octa_id_show(dev, a, buf);
}

static ssize_t color_coordinate_show(struct device *dev, struct device_attribute *a,
				     char *buf)
{
	struct md_info in;
	int ret = md_info_get(dev_get_drvdata(dev), &in);

	return ret ? ret : sysfs_emit(buf, "%u, %u\n", in.coord[0] << 8 | in.coord[1],
				      in.coord[2] << 8 | in.coord[3]);
}

static ssize_t manufacture_date_show(struct device *dev, struct device_attribute *a,
				     char *buf)
{
	struct md_info in;
	int ret = md_info_get(dev_get_drvdata(dev), &in);

	if (ret)
		return ret;
	return sysfs_emit(buf, "%d, %d, %d, %d:%d\n", ((in.date[0] & 0xf0) >> 4) + 2011,
			  in.date[0] & 0x0f, in.date[1] & 0x1f, in.date[2] & 0x1f,
			  in.date[3] & 0x3f);
}

static DEVICE_ATTR_RO(lcd_type);
static DEVICE_ATTR_RO(window_type);
static DEVICE_ATTR_RO(manufacture_code);
static DEVICE_ATTR_RO(cell_id);
static DEVICE_ATTR_RO(octa_id);
static DEVICE_ATTR_RO(SVC_OCTA);
static DEVICE_ATTR_RO(SVC_OCTA_CHIPID);
static DEVICE_ATTR_RO(SVC_OCTA_DDI_CHIPID);
static DEVICE_ATTR_RO(color_coordinate);
static DEVICE_ATTR_RO(manufacture_date);

static struct attribute *md_lcd_attrs[] = {
	&dev_attr_lcd_type.attr, &dev_attr_window_type.attr,
	&dev_attr_manufacture_code.attr, &dev_attr_cell_id.attr, &dev_attr_octa_id.attr,
	&dev_attr_SVC_OCTA.attr, &dev_attr_SVC_OCTA_CHIPID.attr,
	&dev_attr_SVC_OCTA_DDI_CHIPID.attr, &dev_attr_color_coordinate.attr,
	&dev_attr_manufacture_date.attr, NULL,
};
static const struct attribute_group md_lcd_group = { .attrs = md_lcd_attrs };
static const struct attribute_group *md_lcd_groups[] = { &md_lcd_group, NULL };

/* ---- init / stop ----------------------------------------------------- */

/* the 4.9 mdnie_probe() defaults */
static void md_defaults(struct dpu_mdnie *m)
{
	struct md_props *p = &m->p;

	memset(p, 0, sizeof(*p));
	p->scenario = MD_UI;
	p->mode = MD_AUTO;
	p->scr_white_mode = MD_SCR_NONE;
	p->trans_mode = MD_TRANS_ON;
	memset(p->ssr_wrgb, 0xff, 3);		/* crown_a3_s0_sensor_rgb_table */
	memcpy(m->cb_df[0], md_mdnie_color_blind_table, MD_DF_LEN);
	memcpy(m->cb_df[1], md_mdnie_color_blind_hbm_table, MD_DF_LEN);
	m->df[0] = 0xDF;
	m->de[0] = 0xDE;
	m->dd[0] = 0xDD;
	m->info.ret = -ENODATA;
	m->info.ret_id = -ENODATA;
	md_coordinate_tune(m);
}

/* pure calculation check: the centre of the calibration circle is Tune_5 */
static int md_calc_check(void)
{
	u8 o[2][3];

	md_tune_rgb(MD_CAL_X_CENTER, MD_CAL_Y_CENTER, o);
	if (memcmp(o[0], md_vtx[0][5], 3) || memcmp(o[1], md_vtx[1][5], 3))
		return -EDOM;
	return 0;
}

/* decon_drv.c probe, after dpu_panel_bright_init() succeeded (d->dsim mapped) */
int dpu_panel_mdnie_init(struct dpu_dev *d)
{
	struct device_node *np = of_parse_phandle(d->dev->of_node, "samsung,panel", 0);
	const char *stage = "dt";
	struct dpu_mdnie *m;
	u32 at_ms;
	u64 now;
	int ret = -ENODEV, i;

	if (!np)
		return -ENODEV;
	if (of_property_read_u32(np, "samsung,mdnie-at-ms", &at_ms)) {
		of_node_put(np);
		return -ENODEV;		/* not enabled by DT: no lcd/mdnie sysfs */
	}
	if (!d->dsim) {
		ret = -ENXIO;
		goto fail_np;
	}
	stage = "calc";
	ret = md_calc_check();
	if (ret)
		goto fail_np;
	stage = "alloc";
	m = devm_kzalloc(d->dev, sizeof(*m), GFP_KERNEL);
	if (!m) {
		ret = -ENOMEM;
		goto fail_np;
	}
	m->d = d;
	mutex_init(&m->lock);
	INIT_DELAYED_WORK(&m->work, md_work);
	md_defaults(m);

	/* parent of /sys/devices/platform/panel_drv@001/lcd/panel, as 4.9 */
	stage = "panel-dev";
	m->panel_pdev = of_find_device_by_node(np);
	of_node_put(np);
	np = NULL;
	if (!m->panel_pdev) {
		ret = -ENODEV;		/* populated with the root nodes at boot */
		goto fail;
	}
	stage = "lcd";
	m->lcd = lcd_device_register("panel", &m->panel_pdev->dev, m, NULL);
	if (IS_ERR(m->lcd)) {
		ret = PTR_ERR(m->lcd);
		m->lcd = NULL;
		goto fail;
	}
	ret = device_add_groups(&m->lcd->dev, md_lcd_groups);
	if (ret)
		goto fail;
	stage = "mdnie-class";
	ret = class_register(&md_class);
	if (ret)
		goto fail;
	m->class_registered = true;
	for (i = 0; i < ARRAY_SIZE(md_attrs); i++)
		md_attr_ptrs[i] = &md_attrs[i].attr;
	stage = "mdnie-dev";
	m->mdev = device_create_with_groups(&md_class, &m->lcd->dev, 0, m, md_groups, "mdnie");
	if (IS_ERR(m->mdev)) {
		ret = PTR_ERR(m->mdev);
		m->mdev = NULL;
		goto fail;
	}
	stage = "pm";
	m->pm_nb.notifier_call = md_pm_notify;
	ret = register_pm_notifier(&m->pm_nb);
	if (ret)
		goto fail;

	/* 4.9 mdnie_probe() -> mdnie_enable(): the default state goes out at once */
	d->md = m;
	now = ktime_to_ms(ktime_get_boottime());
	mutex_lock(&m->lock);
	m->req_seq = 1;
	md_kick_locked(m, msecs_to_jiffies(at_ms > now ? at_ms - now : 0));
	mutex_unlock(&m->lock);
	pr_info(DPU_MD_PFX "lcd \"panel\" and mdnie sysfs registered under %s, first apply at %u ms uptime (ui / auto)\n",
		dev_name(&m->panel_pdev->dev), at_ms);
	return 0;

fail:
	if (m->mdev)
		device_unregister(m->mdev);
	if (m->class_registered)
		class_unregister(&md_class);
	if (m->lcd)
		lcd_device_unregister(m->lcd);	/* removes its groups too */
	if (m->panel_pdev)
		put_device(&m->panel_pdev->dev);
fail_np:
	of_node_put(np);
	pr_err("hw2 selftest: display FAIL stage=%s err=%d\n", stage, ret);
	return ret;
}

/* decon_drv.c dpu_stop(): no panel command after this returns */
void dpu_panel_mdnie_stop(struct dpu_dev *d)
{
	struct dpu_mdnie *m = d->md;

	if (!m)
		return;
	mutex_lock(&m->lock);
	m->stopped = true;
	mutex_unlock(&m->lock);
	cancel_delayed_work_sync(&m->work);
	unregister_pm_notifier(&m->pm_nb);
}
