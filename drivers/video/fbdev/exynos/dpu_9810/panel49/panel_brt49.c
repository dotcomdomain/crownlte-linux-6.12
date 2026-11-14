// SPDX-License-Identifier: GPL-2.0
/*
 * crownlte sleep-2: the 4.9 S6E3HA8 crown_a3_s0 brightness sequence for any
 * brightness, table mode. Documentation/crownlte/sleep-2.md section 5.
 *
 * Ported from the 4.9 tree (drivers/video/fbdev/exynos/panel/), function by
 * function, with the 4.9 names kept for review:
 *   panel_bl.c  search_tbl(), get_brightness_pac_step(),
 *               get_actual_brightness_index(), is_hbm_brightness(),
 *               is_ext_hbm_brightness(),
 *               get_subdev_actual_brightness_interpolation(),
 *               panel_bl_update_acl_state(), aor_interpolation(),
 *               panel_bl_irc_interpolation() + irc_interpolation()
 *   s6e3ha8.c   mtp_ctoi_v0(), gamma_ctoi_v0(), copy_tpout_center_v0(),
 *               generate_gamma_table_using_lut(),
 *               generate_hbm_gamma_table(), generate_hbm_gamma(),
 *               copy_gamma_maptbl(), copy_aor_maptbl(), getidx_mps_table(),
 *               init_elvss_temp_table() + getidx_elvss_temp_table(),
 *               copy_tset_maptbl() (25 C), the ACL/IRC/POC maptbl getidx
 *   dimming.c   used as is (panel49/dimming.c): init_dimming_info(),
 *               init_dimming_mtp(), process_dimming(), get_dimming_gamma(),
 *               gamma_table_interpolation(), interpolation()
 * Tables: panel49/s6e3ha8_crown_tables.h, generated from the 4.9 headers.
 *
 * Table mode, as 4.9 at probe and whenever its dim flash is not loaded
 * ("dim:table"): init_maptbl_from_table() replaces the gamma/AOR/VINT/
 * ELVSS/IRC maptbls with crown_a3_s0_dimming_*_table (same dimensions, so
 * maptbl_memcpy() copies; checked by the host test). 4.9 later switches to
 * the panel's dim flash (POC reads), which this port does not read.
 * Fixed state, as 4.9 boots: temperature 25 C (TSET 0x19, OVER_ZERO plane),
 * adaptive_control on (ACL power save on), irc_mode 0, no HMD/AOD/xtalk.
 */
#include "dimming.h"

/* the 4.9 build options and sizes the generated tables use */
#define CONFIG_LCD_EXTEND_HBM
#define S6E3HA8_USING_V0_NR_TP			12
#define S6E3HA8_NR_LUMINANCE			74
#define S6E3HA8_CROWN_NR_HBM_LUMINANCE		12
#define S6E3HA8_NR_EXTEND_HBM_LUMINANCE		1
#define S6E3HA8_CROWN_TOTAL_NR_LUMINANCE	87
#define S6E3HA8_GAMMA_CMD_CNT			35
#define S6E3HA8_IRC_VALUE_LEN			17
#define BRT(brt)				((brt) * 100)

#include "s6e3ha8_crown_tables.h"
#include "panel_brt49.h"

#ifndef __KERNEL__
#include <stdint.h>
#endif

#define NR_CROWN_LUM	S6E3HA8_CROWN_TOTAL_NR_LUMINANCE
#define BRT49_VTOTAL	2984		/* brightness_table.vtotal */
#define TARGET_LUM	400		/* S6E3HA8_CROWN_TARGET_LUMINANCE */
#define HBM_TARGET_LUM	700		/* S6E3HA8_CROWN_TARGET_HBM_LUMINANCE */
#define OVER_ZERO	0		/* panel.h temperature plane */
#define ACL_PWRSAVE_ON	1
#define ACL_OPR_08P	3
#define ACL_OPR_15P	5
#define IRC_R_64	8		/* panel_bl.h */

/* panel_bl.h */
#define AOR_TO_RATIO(aor, vtotal) \
	(((aor) * disp_pow(10, 5) / (vtotal) + 5 * disp_pow(10, 0)) / disp_pow(10, 1))
#define VIRTUAL_BASE_LUMINANCE(lum, aor_ratio) \
	((lum) * disp_pow(10, 6) / (disp_pow(10, 4) - (aor_ratio)))
enum { SEARCH_TYPE_EXACT, SEARCH_TYPE_LOWER, SEARCH_TYPE_UPPER };
enum { A_DIMMING = 0, S_DIMMING };

_Static_assert(sizeof(crown_a3_s0_brt_tbl) / sizeof(crown_a3_s0_brt_tbl[0]) == BRT49_NR_ALL,
	       "brt table rows");
_Static_assert(sizeof(crown_a3_s0_dimming_aor_table) == sizeof(crown_a3_s0_aor_table),
	       "table-mode AOR replaces the maptbl (maptbl_memcpy dimensions)");
_Static_assert(sizeof(crown_a3_s0_dimming_irc_table) == sizeof(crown_a3_s0_irc_table),
	       "table-mode IRC replaces the maptbl");
_Static_assert(sizeof(crown_a3_s0_dimming_vint_table) == sizeof(crown_a3_s0_vint_table),
	       "table-mode VINT replaces the maptbl");
_Static_assert(sizeof(crown_a3_s0_dimming_elvss_table) == sizeof(crown_a3_s0_elvss_table),
	       "table-mode ELVSS replaces the maptbl");

/* ---- panel_bl.c ------------------------------------------------------- */

static int search_tbl(const unsigned int *tbl, int sz, int type, int value)
{
	int l = 0, m, r = sz - 1;

	if ((unsigned int)value <= tbl[l])
		return l;
	if ((unsigned int)value >= tbl[r])
		return r;
	while (l <= r) {
		m = l + (r - l) / 2;
		if (tbl[m] == (unsigned int)value)
			return m;
		if (tbl[m] < (unsigned int)value)
			l = m + 1;
		else
			r = m - 1;
	}
	if (type == SEARCH_TYPE_LOWER)
		return r < 0 ? -1 : r;
	if (type == SEARCH_TYPE_UPPER)
		return l > sz - 1 ? -1 : l;
	return -1;
}

#define NR_STEP	((int)(sizeof(crown_a3_s0_brt_to_step_tbl) / sizeof(crown_a3_s0_brt_to_step_tbl[0])))

static int pac_step(int brightness)
{
	int i = search_tbl(crown_a3_s0_brt_to_step_tbl, NR_STEP, SEARCH_TYPE_UPPER, brightness);

	return i > NR_STEP - 1 ? NR_STEP - 1 : i;
}

int brt49_index(int brightness)
{
	int i = search_tbl(crown_a3_s0_brt_tbl, NR_CROWN_LUM, SEARCH_TYPE_UPPER, brightness);

	return i > NR_CROWN_LUM - 1 ? NR_CROWN_LUM - 1 : i;
}

int brt49_row_luminance(int index)
{
	return crown_a3_s0_lum_tbl[index];
}

static int is_hbm(int brightness)
{
	return crown_a3_s0_lum_tbl[brt49_index(brightness)] >
	       crown_a3_s0_lum_tbl[S6E3HA8_NR_LUMINANCE - 1];
}

static int is_ext_hbm(int brightness)
{
	return crown_a3_s0_lum_tbl[brt49_index(brightness)] >
	       crown_a3_s0_lum_tbl[S6E3HA8_NR_LUMINANCE + S6E3HA8_CROWN_NR_HBM_LUMINANCE - 1];
}

static int lum_interpolation(int brightness)
{
	int upper_idx = brt49_index(brightness);
	int lower_idx = upper_idx > 0 ? upper_idx - 1 : 0;
	int lower_lum = crown_a3_s0_lum_tbl[lower_idx];
	int upper_lum = crown_a3_s0_lum_tbl[upper_idx];
	int lower_step = pac_step(crown_a3_s0_brt_tbl[lower_idx]);
	int step = pac_step(brightness);
	int upper_step = pac_step(crown_a3_s0_brt_tbl[upper_idx]);

	return (lower_lum * 100) + (s32)((upper_step == lower_step) ? 0 :
			((s64)(upper_lum - lower_lum) * (step - lower_step) * 100) /
			(s64)(upper_step - lower_step));
}

static int aor_interpolation(const unsigned int *brt_tbl, const unsigned int *lum_tbl,
			     const u8 (*aor_tbl)[2], int size, int size_ui_lum, u32 vtotal,
			     int brightness)
{
	int upper_idx, lower_idx;
	u64 upper_lum, lower_lum;
	u64 upper_brt, lower_brt;
	u64 upper_aor, lower_aor, aor = 0;
	u64 upper_aor_ratio, lower_aor_ratio, aor_ratio = 0;
	u64 intrp_brt = 0, vbase_lum = 0;
	int dimtype;

	upper_idx = search_tbl(brt_tbl, size, SEARCH_TYPE_UPPER, brightness);
	lower_idx = upper_idx > 0 ? upper_idx - 1 : 0;
	upper_lum = lum_tbl[upper_idx] * 100;
	lower_lum = lum_tbl[lower_idx] * 100;
	upper_brt = brt_tbl[upper_idx];
	lower_brt = brt_tbl[lower_idx];
	upper_aor = aor_tbl[upper_idx][0] << 8 | aor_tbl[upper_idx][1];
	lower_aor = aor_tbl[lower_idx][0] << 8 | aor_tbl[lower_idx][1];
	upper_aor_ratio = AOR_TO_RATIO(upper_aor, vtotal);
	lower_aor_ratio = AOR_TO_RATIO(lower_aor, vtotal);

	if (upper_brt == (u64)brightness)
		return (int)upper_aor;

	dimtype = ((upper_aor == lower_aor) ||
		   ((upper_idx < size_ui_lum - 1) &&
		    (u64)(aor_tbl[upper_idx + 1][0] << 8 | aor_tbl[upper_idx + 1][1]) == upper_aor) ||
		   ((lower_idx > 0) &&
		    (u64)(aor_tbl[lower_idx - 1][0] << 8 | aor_tbl[lower_idx - 1][1]) == lower_aor)) ?
		S_DIMMING : A_DIMMING;

	if (dimtype == A_DIMMING) {
		aor_ratio = (interpolation(lower_aor_ratio * disp_pow(10, 2),
					   upper_aor_ratio * disp_pow(10, 2),
					   (s32)((u64)brightness - lower_brt) * disp_pow(10, 1),
					   (s32)(upper_brt - lower_brt) * disp_pow(10, 1)) +
			     5 * disp_pow(10, 1)) / disp_pow(10, 2);
		aor = disp_div64(vtotal * aor_ratio + 5 * disp_pow(10, 3), disp_pow(10, 4));
	} else {
		vbase_lum = VIRTUAL_BASE_LUMINANCE(upper_lum, upper_aor_ratio);
		vbase_lum = disp_pow_round(vbase_lum, 2);
		intrp_brt = interpolation(lower_lum * disp_pow(10, 4), upper_lum * disp_pow(10, 4),
					  (s32)((u64)brightness - lower_brt),
					  (s32)(upper_brt - lower_brt));
		intrp_brt = disp_pow_round(intrp_brt, 4);
		aor_ratio = disp_pow(10, 8) - disp_div64(intrp_brt * disp_pow(10, 6), vbase_lum);
		aor_ratio = disp_pow_round(aor_ratio, 4) / disp_pow(10, 4);
		aor = disp_pow_round(vtotal * aor_ratio, 4) / disp_pow(10, 4);
	}
	return (int)aor;
}

static void irc_interpolation(const unsigned int *brt_tbl, const unsigned int *lum_tbl,
			      const u8 (*irc_tbl)[BRT49_IRC_LEN], int size, int size_ui_lum,
			      u8 *dst, int brightness)
{
	int upper_idx, lower_idx, g, c, i, pow = 4;
	u64 upper_lum, lower_lum, lum;
	u64 upper_brt, lower_brt;
	u64 num;

	upper_idx = search_tbl(brt_tbl, size, SEARCH_TYPE_UPPER, brightness);
	lower_idx = upper_idx > 0 ? upper_idx - 1 : 0;
	upper_lum = lum_tbl[upper_idx];
	lower_lum = lum_tbl[lower_idx];
	upper_brt = brt_tbl[upper_idx];
	lower_brt = brt_tbl[lower_idx];
	lum = interpolation(lower_lum * disp_pow(10, pow), upper_lum * disp_pow(10, pow),
			    (s32)((u64)brightness - lower_brt), (s32)(upper_brt - lower_brt));
	lum = disp_pow_round(lum, 2);
	memcpy(dst, irc_tbl[size_ui_lum - 1], IRC_R_64);

	for (g = 0; g < 3; g++) {
		for (c = 0; c < 3; c++) {
			for (i = 0, num = 0; i <= g; i++)
				num += irc_tbl[size_ui_lum - 1][IRC_R_64 + i * 3 + c];
			dst[IRC_R_64 + g * 3 + c] =
				(u8)((disp_div64(num * lum, lum_tbl[size_ui_lum - 1]) +
				      5 * disp_pow(10, pow - 1)) / disp_pow(10, pow));
			for (i = 0; i < g; i++)
				dst[IRC_R_64 + g * 3 + c] -= dst[IRC_R_64 + i * 3 + c];
		}
	}
}

/* ---- s6e3ha8.c --------------------------------------------------------- */

static void gamma_ctoi_v0(s32 (*dst)[MAX_COLOR], const u8 *hbm, int nr_tp)
{
	unsigned int i, c, pos = 1;

	for (i = nr_tp - 1; i > 1; i--) {
		for_each_color(c) {
			if (i == (unsigned int)nr_tp - 1)
				dst[i][c] = ((hbm[0] >> c) & 0x01) << 8 | hbm[pos++];
			else
				dst[i][c] = hbm[pos++];
		}
	}
	dst[1][RED] = (hbm[pos + 0] >> 4) & 0xF;
	dst[1][GREEN] = hbm[pos + 0] & 0xF;
	dst[1][BLUE] = (hbm[pos + 1] >> 4) & 0xF;
	dst[0][RED] = hbm[pos + 1] & 0xF;
	dst[0][GREEN] = (hbm[pos + 2] >> 4) & 0xF;
	dst[0][BLUE] = hbm[pos + 2] & 0xF;
}

/* 4.9 takes "char *src": unsigned on arm64, as u8 here */
static void mtp_ctoi_v0(s32 (*dst)[MAX_COLOR], const u8 *src, int nr_tp)
{
	int i, c, pos = 1, sign;

	for (i = nr_tp - 1; i > 1; i--) {
		for_each_color(c) {
			if (i == nr_tp - 1) {
				sign = (src[0] & 0x01) ? -1 : 1;
				dst[i][c] = sign * src[pos];
				pos += 1;
			} else {
				sign = (src[pos] & 0x80) ? -1 : 1;
				dst[i][c] = sign * (src[pos] & 0x7F);
				pos += 1;
			}
		}
	}
	dst[1][RED] = (src[pos + 0] >> 4) & 0xF;
	dst[1][GREEN] = src[pos + 0] & 0xF;
	dst[1][BLUE] = (src[pos + 1] >> 4) & 0xF;
	dst[0][RED] = src[pos + 1] & 0xF;
	dst[0][GREEN] = (src[pos + 2] >> 4) & 0xF;
	dst[0][BLUE] = src[pos + 2] & 0xF;
}

static void copy_tpout_center_v0(u8 *output, u32 value, u32 v, u32 color)
{
	int index = (S6E3HA8_USING_V0_NR_TP - v - 1);

	if (v == S6E3HA8_USING_V0_NR_TP - 1) {
		output[0] &= ~(1 << color);
		output[0] |= ((value & 0x0100) ? 1 : 0) << color;
		output[color + 1] = value & 0x00FF;
	} else if (v == 1) {
		if (color == RED) {
			output[index * MAX_COLOR + 1] &= ~(0xF << 4);
			output[index * MAX_COLOR + 1] |= (value & 0xF) << 4;
		} else if (color == GREEN) {
			output[index * MAX_COLOR + 1] &= ~0xF;
			output[index * MAX_COLOR + 1] |= (value & 0xF);
		} else if (color == BLUE) {
			output[index * MAX_COLOR + 2] &= ~(0xF << 4);
			output[index * MAX_COLOR + 2] |= (value & 0xF) << 4;
		}
	} else if (v == 0) {
		if (color == RED) {
			output[(index - 1) * MAX_COLOR + 2] &= ~0xF;
			output[(index - 1) * MAX_COLOR + 2] |= (value & 0xF);
		} else if (color == GREEN) {
			output[(index - 1) * MAX_COLOR + 3] &= ~(0xF << 4);
			output[(index - 1) * MAX_COLOR + 3] |= (value & 0xF) << 4;
		} else if (color == BLUE) {
			output[(index - 1) * MAX_COLOR + 3] &= ~0xF;
			output[(index - 1) * MAX_COLOR + 3] |= (value & 0xF);
		}
	} else {
		output[index * MAX_COLOR + color + 1] = value & 0x00FF;
	}
}

static void put_gamma(u8 *dst, s32 (*g)[MAX_COLOR])
{
	int v, c;

	for (v = S6E3HA8_USING_V0_NR_TP - 1; v >= 0; v--)
		for_each_color(c)
			copy_tpout_center_v0(dst, g[v][c], v, c);
}

/* generate_gamma_table_using_lut() + generate_hbm_gamma_table() */
int brt49_init(struct brt49_panel *p)
{
	static struct dimming_init_info init = {
		.name = "s6e3ha8_crown_a3_s0",
		.nr_tp = S6E3HA8_USING_V0_NR_TP,
		.tp = s6e3ha8_crown_tp,
		.nr_luminance = S6E3HA8_NR_LUMINANCE,
		.vregout = 114085069LL,	/* 6.8 * 2^24 */
		.bitshift = 24,
		.vt_voltage = { 0, 12, 24, 36, 48, 60, 72, 84, 96, 108,
				138, 148, 158, 168, 178, 186, },
		.v0_voltage = { 0, 6, 12, 18, 24, 30, 36, 42, 48, 54,
				60, 66, 72, 78, 84, 90, },
		.target_luminance = TARGET_LUM,
		.target_gamma = 220,
		.dim_lut = crown_a3_s0_dimming_lut,
	};
	/* dimming.c keeps state in these tables and globals: run it once */
	static struct dimming_info *dim_info;
	static u8 done_mtp[BRT49_MTP_LEN];
	s32 mtp[S6E3HA8_USING_V0_NR_TP][MAX_COLOR];
	s32 nor[S6E3HA8_USING_V0_NR_TP][MAX_COLOR], hbm[S6E3HA8_USING_V0_NR_TP][MAX_COLOR];
	s32 out[S6E3HA8_USING_V0_NR_TP][MAX_COLOR];
	int i;

	p->ready = 0;
	memset(p->gamma, 0, sizeof(p->gamma));
	if (dim_info && memcmp(done_mtp, p->mtp, sizeof(done_mtp))) {
		pr_err("brt49: MTP changed since the first computation, refused\n");
		return -EINVAL;
	}
	if (!dim_info) {
		dim_info = kzalloc(sizeof(*dim_info), GFP_KERNEL);
		if (!dim_info)
			return -EINVAL;
		if (init_dimming_info(dim_info, &init)) {
			kfree(dim_info);
			dim_info = NULL;
			return -EINVAL;
		}
		mtp_ctoi_v0(mtp, p->mtp, S6E3HA8_USING_V0_NR_TP);
		init_dimming_mtp(dim_info, mtp);
		process_dimming(dim_info);
		memcpy(done_mtp, p->mtp, sizeof(done_mtp));
	}
	for (i = 0; i < S6E3HA8_NR_LUMINANCE; i++)
		get_dimming_gamma(dim_info, crown_a3_s0_lum_tbl[i], p->gamma[i],
				  copy_tpout_center_v0);

	gamma_ctoi_v0(nor, p->gamma[S6E3HA8_NR_LUMINANCE - 1], S6E3HA8_USING_V0_NR_TP);
	gamma_ctoi_v0(hbm, p->hbm, S6E3HA8_USING_V0_NR_TP);
	for (i = S6E3HA8_NR_LUMINANCE; i < NR_CROWN_LUM; i++) {
		if (i < S6E3HA8_NR_LUMINANCE + S6E3HA8_CROWN_NR_HBM_LUMINANCE)
			gamma_table_interpolation(nor, hbm, out, S6E3HA8_USING_V0_NR_TP,
						  crown_a3_s0_lum_tbl[i] - TARGET_LUM,
						  HBM_TARGET_LUM - TARGET_LUM);
		else
			memcpy(out, hbm, sizeof(out));
		put_gamma(p->gamma[i], out);
	}
	p->ready = 1;
	return 0;
}

/* generate_hbm_gamma() at props.brightness_of_step */
static void hbm_gamma(const struct brt49_panel *p, int index, int bos, u8 *dst)
{
	s32 nor[S6E3HA8_USING_V0_NR_TP][MAX_COLOR], hbm[S6E3HA8_USING_V0_NR_TP][MAX_COLOR];
	s32 out[S6E3HA8_USING_V0_NR_TP][MAX_COLOR];
	int lower_idx = index > 0 ? index - 1 : 0;
	u32 upper_lum = crown_a3_s0_lum_tbl[index], lower_lum = crown_a3_s0_lum_tbl[lower_idx];
	u32 upper_brt = crown_a3_s0_brt_tbl[index], lower_brt = crown_a3_s0_brt_tbl[lower_idx];
	u32 nor_max_lum = crown_a3_s0_lum_tbl[S6E3HA8_NR_LUMINANCE - 1];
	u32 hbm_max_lum = crown_a3_s0_lum_tbl[S6E3HA8_NR_LUMINANCE +
					      S6E3HA8_CROWN_NR_HBM_LUMINANCE - 1];
	int luminance;

	gamma_ctoi_v0(nor, p->gamma[S6E3HA8_NR_LUMINANCE - 1], S6E3HA8_USING_V0_NR_TP);
	gamma_ctoi_v0(hbm, p->hbm, S6E3HA8_USING_V0_NR_TP);
	luminance = interpolation(lower_lum, upper_lum, (s32)((u64)bos - lower_brt),
				  (s32)(upper_brt - lower_brt));
	if (luminance <= HBM_TARGET_LUM)
		gamma_table_interpolation(nor, hbm, out, S6E3HA8_USING_V0_NR_TP,
					  luminance - nor_max_lum, hbm_max_lum - nor_max_lum);
	else
		memcpy(out, hbm, sizeof(out));
	memset(dst, 0, BRT49_GAMMA_LEN);	/* 4.9: byte 0 bits 7..3 stay 0 */
	put_gamma(dst, out);
}

static void add(struct brt49_seq *s, u8 ofs, const u8 *data, int len)
{
	s->pkt[s->n].ofs = ofs;
	s->pkt[s->n].len = len;
	memcpy(s->pkt[s->n].data, data, len);
	s->n++;
}

/* panel_bl_set_brightness() + crown_a3_s0_set_bl_cmdtbl */
int brt49_build(const struct brt49_panel *p, int brightness, struct brt49_seq *s)
{
	static const u8 key2_on[] = { 0xF0, 0x5A, 0x5A }, key2_off[] = { 0xF0, 0xA5, 0xA5 };
	u8 b[BRT49_MAX_PKT];
	int idx, irc_brt;

	memset(s, 0, sizeof(*s));
	if (!p->ready || brightness < 0 || brightness > BRT49_MAX)
		return -EINVAL;
	s->brightness = brightness;
	s->step = pac_step(brightness);
	s->brightness_of_step = crown_a3_s0_brt_to_step_tbl[s->step];
	idx = s->index = brt49_index(brightness);
	s->luminance = crown_a3_s0_lum_tbl[idx];
	s->lum_intrp = lum_interpolation(brightness);
	s->hbm = is_hbm(brightness);
	s->acl_opr = s->hbm ? ACL_OPR_08P : ACL_OPR_15P;

	add(s, 0, key2_on, sizeof(key2_on));

	/* CA gamma: copy_gamma_maptbl() */
	b[0] = 0xCA;
	if (s->hbm)
		hbm_gamma(p, idx, s->brightness_of_step, &b[1]);
	else
		memcpy(&b[1], p->gamma[idx], BRT49_GAMMA_LEN);
	add(s, 0, b, 1 + BRT49_GAMMA_LEN);

	/* B1 AOR: copy_aor_maptbl() */
	s->aor = s->hbm ? (crown_a3_s0_dimming_aor_table[idx][0] << 8 |
			   crown_a3_s0_dimming_aor_table[idx][1]) :
		 aor_interpolation(crown_a3_s0_brt_tbl, crown_a3_s0_lum_tbl,
				   crown_a3_s0_dimming_aor_table, NR_CROWN_LUM,
				   S6E3HA8_NR_LUMINANCE, BRT49_VTOTAL, s->brightness_of_step);
	b[0] = CROWN_A3_S0_AOR[0];
	b[1] = (s->aor >> 8) & 0xFF;
	b[2] = s->aor & 0xFF;
	add(s, 0, b, sizeof(CROWN_A3_S0_AOR));

	/* B5 TSET (25 C) / MPS / ELVSS */
	b[0] = CROWN_A3_S0_TSET_MPS_ELVSS[0];
	b[1] = 25;
	b[2] = crown_a3_s0_mps_table[s->luminance <= 39 ? 0 : 1][0];
	b[3] = crown_a3_s0_dimming_elvss_table[OVER_ZERO][idx][0];
	add(s, 0, b, sizeof(CROWN_A3_S0_TSET_MPS_ELVSS));

	/* B0 16, B5: ELVSS temp (init_elvss_temp_table) */
	b[0] = CROWN_A3_S0_ELVSS_TEMP[0];
	b[1] = idx < S6E3HA8_NR_LUMINANCE ? p->elvss_temp0 : p->elvss_temp1;
	add(s, 22, b, sizeof(CROWN_A3_S0_ELVSS_TEMP));

	/* F4 VGH (fixed) / VINT */
	memcpy(b, CROWN_A3_S0_VGH_VINT, sizeof(CROWN_A3_S0_VGH_VINT));
	b[2] = crown_a3_s0_dimming_vint_table[OVER_ZERO][idx][0];
	add(s, 0, b, sizeof(CROWN_A3_S0_VGH_VINT));

	/* B4 ACL control: frame avg (pwrsave), start point (HBM), OPR */
	memcpy(b, CROWN_A3_S0_ACL_CONTROL, sizeof(CROWN_A3_S0_ACL_CONTROL));
	b[2] = crown_a3_s0_acl_frame_avg_table[ACL_PWRSAVE_ON][0];
	memcpy(&b[3], crown_a3_s0_acl_start_point_table[s->hbm], 2);
	b[6] = crown_a3_s0_acl_opr_table[s->acl_opr][0];
	add(s, 0, b, sizeof(CROWN_A3_S0_ACL_CONTROL));
	add(s, 0x0F, CROWN_A3_S0_ACL_DIM_FRM, sizeof(CROWN_A3_S0_ACL_DIM_FRM));
	b[0] = CROWN_A3_S0_ACL_ONOFF[0];
	b[1] = crown_a3_s0_acl_onoff_table[ACL_PWRSAVE_ON][0];
	add(s, 0, b, sizeof(CROWN_A3_S0_ACL_ONOFF));

	/* B0 12, B8 IRC: panel_bl_irc_interpolation(), then the IRC mode byte */
	irc_brt = s->brightness_of_step;
	if (is_ext_hbm(irc_brt))
		irc_brt = crown_a3_s0_brt_tbl[S6E3HA8_NR_LUMINANCE +
					      S6E3HA8_CROWN_NR_HBM_LUMINANCE - 1];
	b[0] = CROWN_A3_S0_IRC_VALUE[0];
	irc_interpolation(crown_a3_s0_brt_tbl, crown_a3_s0_lum_tbl,
			  crown_a3_s0_dimming_irc_table, NR_CROWN_LUM,
			  S6E3HA8_NR_LUMINANCE, &b[1], irc_brt);
	b[2] = crown_a3_s0_irc_mode_table[0][0];
	add(s, 18, b, 1 + BRT49_IRC_LEN);
	add(s, 0, CROWN_A3_S0_IRC_ON, sizeof(CROWN_A3_S0_IRC_ON));

	add(s, 0x06, CROWN_A3_S0_POC_COMP1, sizeof(CROWN_A3_S0_POC_COMP1));
	b[0] = CROWN_A3_S0_POC_COMP2[0];
	memcpy(&b[1], crown_a3_s0_poc_comp_table[idx], 2);
	add(s, 0x53, b, sizeof(CROWN_A3_S0_POC_COMP2));
	add(s, 0, CROWN_A3_S0_GAMMA_UPDATE_ENABLE, sizeof(CROWN_A3_S0_GAMMA_UPDATE_ENABLE));
	add(s, 0, key2_off, sizeof(key2_off));
	return 0;
}
