/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte sleep-2: the 4.9 S6E3HA8 crown_a3_s0 brightness ("PANEL_SET_BL_SEQ")
 * for any brightness 0..44700, table mode (4.9 "dim:table"): gamma from the
 * panel's MTP through 4.9's own dimming.c, AOR/ELVSS/VINT/IRC from the 4.9
 * table-mode dimming tables, the 4.9 PAC-step and interpolation rules
 * (panel_bl.c, s6e3ha8.c). Pure computation: no I/O, builds in the kernel
 * and on the host (tools/testing/crownlte/panel-brt-test.c).
 */
#ifndef __PANEL49_PANEL_BRT49_H__
#define __PANEL49_PANEL_BRT49_H__

#ifdef __KERNEL__
#include <linux/types.h>
#endif

#define BRT49_NR_TP		12	/* S6E3HA8_USING_V0_NR_TP */
#define BRT49_GAMMA_LEN		34	/* S6E3HA8_GAMMA_CMD_CNT - 1 */
#define BRT49_MTP_LEN		34	/* S6E3HA8_MTP_LEN, DCS read C8 */
#define BRT49_IRC_LEN		17	/* S6E3HA8_IRC_VALUE_LEN */
#define BRT49_NR_LUM		74	/* S6E3HA8_NR_LUMINANCE */
#define BRT49_NR_HBM		12	/* S6E3HA8_CROWN_NR_HBM_LUMINANCE */
#define BRT49_NR_ALL		87	/* + CONFIG_LCD_EXTEND_HBM row */
#define BRT49_MAX		44700	/* BRT(447) */
#define BRT49_NR_PKT		15
#define BRT49_MAX_PKT		(1 + BRT49_GAMMA_LEN)

/* the panel's own values, read once (4.9 panel probe resources) */
struct brt49_panel {
	unsigned char mtp[BRT49_MTP_LEN];	/* C8, 34 bytes */
	unsigned char hbm[BRT49_GAMMA_LEN];	/* B3 at offset 2 */
	unsigned char elvss_temp0, elvss_temp1;	/* B5[22], B5[23] */
	/* computed by brt49_init(): the 4.9 gamma maptbl, rows 0..86 */
	unsigned char gamma[BRT49_NR_ALL][BRT49_GAMMA_LEN];
	int ready;
};

struct brt49_pkt {
	unsigned char ofs;		/* "B0 <ofs>" first when != 0 */
	unsigned char len;
	unsigned char data[BRT49_MAX_PKT];
};

/* what 4.9's panel_bl_set_brightness() logs, and the packets */
struct brt49_seq {
	int brightness, step, brightness_of_step, index, luminance;
	int lum_intrp;		/* luminance x 100, 4.9 actual_brightness_intrp */
	int hbm, acl_opr, aor;
	int n;
	struct brt49_pkt pkt[BRT49_NR_PKT];
};

/* 0, or -EINVAL when the MTP/dimming computation fails (nothing usable) */
int brt49_init(struct brt49_panel *p);
/* 0, or -EINVAL (not initialised / out of range): no packet built then */
int brt49_build(const struct brt49_panel *p, int brightness, struct brt49_seq *s);
/* the 4.9 row index of a brightness (search UPPER in crown_a3_s0_brt_tbl) */
int brt49_index(int brightness);
int brt49_row_luminance(int index);

#endif
