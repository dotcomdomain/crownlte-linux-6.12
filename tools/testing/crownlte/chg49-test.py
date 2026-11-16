#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
chg-49: owner gates G-CHG-CURRENT (+ 9 V sub-switch) and G-CHG-CV against 4.9.

Compiles the driver's own mx_kick_check() (with the 4.9 policy step
mx_kick_t49(), the chg-49 step mx_chg49_step() and its writes, the fallback,
and the register checks), mx_aicl_work() and mx_chg49_unbind() on the host,
cut out of drivers/power/supply/max77705-ro-battery.c, over stub registers
(CNFG_02/03/04/09, CNFG_00, INT_OK, DETAILS_00) in a closed loop: every poll
samples what the previous poll wrote. Runs it poll by poll (10 s) against
kick49-test.py's model of 4.9's sec_battery.c (Sec49, extended with
siop_level and the charger float voltage) plus a model of 4.9's
sec_bat_set_charging_current(), sec_bat_set_rp_current(),
sec_bat_check_afc_temp(), sec_bat_check_mix_temp(), the siop limits, the
swelling currents and the charger's AICL, written from the 4.9 source.

Checked every poll:
  - 4.9 charges (kick expected) -> the driver kicks and CNFG_09/02/03 hold
    4.9's input/charging/topoff values for the cable type (G-CHG-CURRENT
    armed), CNFG_04 4.9's float voltage (G-CHG-CV armed);
  - 4.9 has charging off -> no field went up in this poll (the owner rule),
    except the unplug, which puts the probe values and CV 4350 mV back;
  - the cable types the driver leaves alone (PD, wireless, a 9 V input
    without the sub-switch) -> the probe values;
  - writes only to the four registers, fields only, CV only 4350/4150 mV;
    each injected write/read-back failure -> the probe values for the rest
    of the sequence and the kick goes on as int14; a failed fallback -> no
    kick for the rest of the sequence;
  - gates closed -> no write at all, the kick decision as kick49-test.

Usage: chg49-test.py [--src TREE] [--seqs N] [--polls N] [--seed S]
"""
import argparse
import importlib.util
import os
import random
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.dont_write_bytecode = True          # no __pycache__ in the tree
spec =importlib.util.spec_from_file_location("kick49", os.path.join(HERE, "kick49-test.py"))
k49 = importlib.util.module_from_spec(spec)
spec.loader.exec_module(k49)
Sec49, cut_func = k49.Sec49, k49.cut_func

DRV = "drivers/power/supply/max77705-ro-battery.c"
FUNCS = ("conv_chgin_ilim", "conv_chg_cc_ma", "conv_float_mv", "chg_dtls_status",
         "mx_sample_fresh", "mx_kick_therm_bad", "t49_event", "t49_off",
         "t49_set_status", "t49_set_charge", "t49_cisd_check", "t49_input_health",
         "t49_safety_step", "t49_recharge_due", "mx_kick_t49", "mx_kick_t49_limit",
         "mx_cnfg00_ok", "mx_kick_batt_input", "c49_ilim_code", "c49_cc_code", "c49_to_code",
         "c49_cv_code", "conv_topoff_ma", "mx_c49_live", "mx_chg49_type", "mx_chg49_table",
         "mx_chg49_target", "mx_chg49_set", "mx_c49_exp", "mx_chg49_fail", "mx_chg49_apply",
         "mx_chg49_step", "mx_kick_check", "mx_aicl_work", "mx_chg49_arm", "mx_chg49_unbind")
# the probe-time registers of the int14 SDP trials (cc 450, cv 4350, ilim 500)
P02, P03, P04, P09, P00 = 0x09, 0x02, 0x13, 0x13, 0x15
NONE, USB, TA_C, WL = 1, 4, 3, 10       # the driver's s->cable values
# test cable kinds -> (driver cable, BC_STATUS, CC_STATUS0, PD_STATUS1, VBYP)
K_NONE, K_SDP, K_CDP, K_DCP, K_DCP_RP3, K_DCP_RP2, K_SDP_RP3, K_PRCHG, K_DCDTMO, \
    K_NOBC, K_PD, K_WL, K_HV, K_SDP_RP2, K_CDP_PR, K_CDP_RP3 = range(16)
KIND = {
    K_NONE: (NONE, 0x00, 0x00, 0x00, 0),
    K_SDP: (USB, 0x81, 0x11, 0x00, 4900),
    K_CDP: (5, 0x82, 0x11, 0x00, 4900),
    K_DCP: (TA_C, 0x83, 0x11, 0x00, 4900),
    K_DCP_RP3: (TA_C, 0x83, 0x31, 0x00, 4900),
    K_DCP_RP2: (TA_C, 0x83, 0x21, 0x00, 4900),
    K_SDP_RP3: (USB, 0x81, 0x31, 0x00, 4900),
    K_PRCHG: (USB, 0x81 | (1 << 3), 0x11, 0x00, 4900),   # SDP + Samsung 2 A PRCHGTYP
    K_DCDTMO: (USB, 0x81 | 0x04, 0x11, 0x00, 4900),      # SDP + DCD timeout
    K_NOBC: (TA_C, 0x80, 0x11, 0x00, 4900),              # VBUS, no BC1.2 result
    K_PD: (TA_C, 0x83, 0x31, 0x10, 4900),                # PSRDY
    K_WL: (WL, 0x00, 0x00, 0x00, 0),
    K_HV: (TA_C, 0x83, 0x11, 0x00, 9100),
    K_SDP_RP2: (USB, 0x81, 0x21, 0x00, 4900),
    K_CDP_PR: (5, 0x82 | (4 << 3), 0x11, 0x00, 4900),    # CDP + Apple 2 A: UNOFFICIAL TA
    K_CDP_RP3: (5, 0x82, 0x31, 0x00, 4900),              # 4.9 applies Rp only to USB and TA
}
# injections (bit mask): the next chg-49 write fails / reads back wrong / the
# fallback writes fail too / USB-C status unreadable in this poll
INJ_WFAIL, INJ_RBBAD, INJ_FBFAIL, INJ_USBC = 1, 2, 4, 8
# something else (the USB-C firmware, G-OTG) set CNFG_09 to 1225 mA before the poll
INJ_EXT09, EXT09 = 16, 0x30


def build(src, tmp):
    text = open(os.path.join(src, DRV)).read()
    defs = []
    for l in text.splitlines():
        if re.match(r"#define\s+(T49_\w+|C49_\w+|MX_C49_\w+|KICK_\w+|DTLS01_\w+|DTLS00_\w+|IN_DTLS_\w+|"
                    r"CNFG00_\w+|CHG_REG_\w+|CHG_NUM_CNFG|INT_OK_\w+|CC0_\w+|PD1_\w+|BC_\w+|CHGTYP_\w+|"
                    r"MX_RESTART_CHG|MX_ADDR_CHG|THERM_\w+|DC_FMT|DC_ARG)\b", l):
            defs.append(l)
    blocks = []
    for pat in (r"^enum c49_type \{.*?^\};\n", r"^static const char \* const c49_type_name.*?^\};\n",
                r"^struct mx_c49 \{.*?^\};\n", r"^static const struct \{\n\tu8 reg, mask;.*?^\} c49_regs\[\] = .*?^\};\n"):
        mm = re.search(pat, text, re.M | re.S)
        if not mm:
            sys.exit("chg49-test: block not found: " + pat)
        blocks.append(mm.group(0))
    body = "".join(cut_func(text, n) for n in FUNCS)
    c = r"""
#include <stdio.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint64_t u64; typedef int64_t s64; typedef int8_t s8;
#define BIT(n) (1U << (n))
#define max(a, b) ((a) > (b) ? (a) : (b))
#define min(a, b) ((a) < (b) ? (a) : (b))
#define clamp(v, lo, hi) min(max(v, lo), hi)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define EPERM 1
static u64 div_u64(u64 a, unsigned int b) { return a / b; }
static s64 div_s64(s64 a, int b) { return a / b; }
enum { POWER_SUPPLY_STATUS_UNKNOWN, POWER_SUPPLY_STATUS_CHARGING, POWER_SUPPLY_STATUS_DISCHARGING,
       POWER_SUPPLY_STATUS_NOT_CHARGING, POWER_SUPPLY_STATUS_FULL };
enum { POWER_SUPPLY_HEALTH_UNKNOWN, POWER_SUPPLY_HEALTH_GOOD };
enum mx_cable { CABLE_NONE = 1, CABLE_TA = 3, CABLE_USB = 4, CABLE_USB_CDP = 5, CABLE_WIRELESS = 10 };
enum mx_therm_id { THERM_BATT, THERM_CHG, THERM_USB, THERM_NUM };
struct work_struct { int x; };
struct delayed_work { struct work_struct work; };
struct mx_therm { void *ch; };
""" + "\n".join(defs) + "\n" + blocks[0] + blocks[2] + r"""
struct mx_ro {
	u8 t49_health, t49_status, t49_ev, t49_dcnt;
	bool t49_online, t49_swell, t49_block, t49_mix, t49_wpc_limit;
	bool t49_mode_none, t49_rechg, t49_rechg_edge, t49_stop_timer;
	s8 t49_disp;
	u8 t49_cisd_cnt;
	bool t49_cisd_ov, t49_vbatovlo;
	u8 t49_chg_mode;
	u64 t49_expired_ms, t49_prev_s, t49_poll_s;
	bool restart_en, restart_off, chg_reinit, stopping, kick_policy_stop, kick_dead;
	u8 chg_cfg0[16];
	unsigned long writes;
	struct mx_therm therm[THERM_NUM];
	bool c49_cur_en, c49_hv_en, c49_cv_en, c49_dead, c49_unsafe;
	u8 c49_exp02, c49_exp03, c49_exp04, c49_exp09;
	int siop;
	bool t49_cv_drop, c49_chg_limit, t49_cont;
	int c49_tgt_siop, c49_tgt_aicl;
	int c49_max_mw, c49_aicl_ma;
	bool c49_aicl_run;
	u8 c49_hv_cnt;
	int c49_last_type;
	struct mx_c49 c49_tgt;
	const char *c49_why;
	unsigned long c49_writes, c49_fails, aicl_steps;
	unsigned int c49_logs;
	bool c49_autoibus_logged;
	struct delayed_work aicl;
	void *adap, *dev;
};
struct mx_snap {
	bool valid, present;
	u8 int_ok, dtls0, dtls1, cnfg00, cnfg02, cnfg03, cnfg04, cnfg09;
	u64 t_ms;
	const char *in_fault;
	int bc, cc0, pd1, vbyp_mv, vcell_mv, avgvcell_mv, iavg_ma, capacity, vmax_uv;
	bool therm_ok[THERM_NUM], therm_fresh[THERM_NUM], therm_in_table[THERM_NUM];
	int therm_dc[THERM_NUM];
	int cable, status, health, input_ma;
};
""" + blocks[3] + r"""
static struct mx_ro M, *g_m = &M;
static u8 reg[256];			/* the charger, 0x69 */
static int inj_wfail, inj_rbbad, inj_fbfail;
static unsigned long nwr, nwr_bad, n_aicl_q;
static int exynos9810_display_is_on(void) { return -19; }
static u64 g_now_ms;
#define ktime_get_boottime() 0
#define ktime_to_ms(x) (g_now_ms + (x))
#define dev_err(dev, ...) do { (void)(dev); } while (0)
#define dev_info(dev, ...) do { (void)(dev); } while (0)
#define dev_warn(dev, ...) do { (void)(dev); } while (0)
#define mutex_lock(l) do { } while (0)
#define mutex_unlock(l) do { } while (0)
#define container_of(p, t, f) (g_m)
#define to_delayed_work(w) (w)
#define msecs_to_jiffies(x) (x)
static int system_power_efficient_wq;
static void queue_delayed_work(int wq, struct delayed_work *w, int d) { (void)wq; (void)w; (void)d; n_aicl_q++; }
static int mx_read_u8(struct mx_ro *m, u16 addr, u8 r, u8 *v)
{
	(void)m; (void)addr;
	*v = reg[r];
	return 0;
}
static int mx_chg49_write(void *adap, u8 r, u8 old, u8 mask, u8 field)
{
	u8 v = (old & ~mask) | (field & mask);
	bool ok = (r == 0xc0 && mask == 0x7f && field <= 0x77) || (r == 0xb9 && mask == 0x3f && field <= 0x39) ||
		  (r == 0xba && mask == 0x07 && field <= 0x05) ||
		  (r == 0xbb && mask == 0x3f && (field == 0x13 || field == 0x03));
	(void)adap;
	nwr++;
	if (!ok) {			/* the real mx_chg49_write() refuses these */
		nwr_bad++;
		return -1;
	}
	if (g_m->c49_dead && inj_fbfail)
		return -5;		/* the fallback write fails too */
	if (inj_wfail) {
		inj_wfail = 0;
		return -5;
	}
	if (inj_rbbad) {
		inj_rbbad = 0;
		reg[r] = v ^ 0x01;	/* the charger did not take it */
		return 0;
	}
	reg[r] = v;
	return 0;
}
""" + body + r"""
int main(void)
{
	long long t;
	int tb, tc, tu, cable, bc, cc0, pd1, vbyp, v, cap, dtls, iavg, lcd, siop, aicl, bi, inj;
	int cur, hv, cv, dead_ck;

	while (scanf("%lld %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d", &t, &tb, &tc, &tu,
		     &cable, &bc, &cc0, &pd1, &vbyp, &v, &cap, &dtls, &iavg, &lcd, &siop, &aicl, &bi,
		     &inj, &cur, &hv, &cv) == 21) {
		struct mx_snap s;
		const char *why;
		unsigned long w0;
		int i;

		if (cable == 0) {	/* new sequence: probe */
			memset(&M, 0, sizeof(M));
			memset(reg, 0, sizeof(reg));
			reg[0xb7] = """ + str(P00) + r"""; reg[0xb9] = """ + str(P02) + r""";
			reg[0xba] = """ + str(P03) + r"""; reg[0xbb] = """ + str(P04) + r""";
			reg[0xc0] = """ + str(P09) + r""";
			for (i = 0xb7; i <= 0xc5; i++)
				M.chg_cfg0[i - 0xb7] = reg[i];
			M.t49_expired_ms = T49_EXPIRED_MS;
			M.t49_disp = -1;
			M.siop = 100;
			M.c49_last_type = -1;
			M.c49_cur_en = cur;
			M.c49_hv_en = cur && hv;
			M.c49_cv_en = cv;
			for (i = 0; i < THERM_NUM; i++)
				M.therm[i].ch = &M;
			mx_chg49_arm(&M);
			inj_wfail = inj_rbbad = inj_fbfail = 0;
			continue;
		}
		g_now_ms = (u64)t * 1000;
		M.siop = siop;
		M.t49_disp = (s8)lcd;
		inj_wfail = !!(inj & """ + str(INJ_WFAIL) + r""");
		inj_rbbad = !!(inj & """ + str(INJ_RBBAD) + r""");
		inj_fbfail = !!(inj &""" + str(INJ_FBFAIL) + r""");
		/* (only while chg-49 still manages the register, as the model) */
		if ((inj & """ + str(INJ_EXT09) + r""") && !M.c49_dead && !M.c49_unsafe)
			reg[0xc0] = """ + str(EXT09) + r""";
		memset(&s, 0, sizeof(s));
		s.valid = true;
		s.t_ms = g_now_ms;
		s.present = true;
		s.cable = cable;
		s.bc = (inj & """ + str(INJ_USBC) + r""") ? -5 : bc;
		s.cc0 = cc0;
		s.pd1 = pd1;
		s.vbyp_mv = vbyp;
		s.vcell_mv = s.avgvcell_mv = v;
		s.capacity = cap;
		s.iavg_ma = iavg;
		s.dtls1 = (u8)dtls;
		s.cnfg00 = reg[0xb7];
		s.cnfg02 = reg[0xb9];
		s.cnfg03 = reg[0xba];
		s.cnfg04 = reg[0xbb];
		s.cnfg09 = reg[0xc0];
		/* INT_OK: BATP, CHGIN or WCIN; AICL_OK clear while AICL is active */
		s.int_ok = INT_OK_BATP | (aicl ? 0 : INT_OK_AICL) |
			   (cable == CABLE_WIRELESS ? INT_OK_WCIN : cable != CABLE_NONE ? INT_OK_CHGIN : 0);
		s.dtls0 = DTLS00_AUTOIBUS | (cable == CABLE_WIRELESS ? (3 << 3) : cable != CABLE_NONE ? (3 << 5) : 0);
		s.in_fault = cable == CABLE_NONE ? "no valid input (CHGIN/WCIN_OK with DTLS 11)" : NULL;
		/* wireless: the WCIN limit (CNFG_10, never written by chg-49): 500 mA here */
		s.input_ma = cable == CABLE_NONE ? 0 : cable == CABLE_WIRELESS ? 500 : conv_chgin_ilim(s.cnfg09);
		s.vmax_uv = cable == CABLE_NONE ? 0 : vbyp > 7500 ? 9000000 : 5000000;
		s.health = bi ? POWER_SUPPLY_HEALTH_GOOD : POWER_SUPPLY_HEALTH_UNKNOWN;
		s.status = cable == CABLE_NONE ? POWER_SUPPLY_STATUS_DISCHARGING : chg_dtls_status(dtls);
		for (i = 0; i < THERM_NUM; i++) {
			s.therm_ok[i] = s.therm_fresh[i] = s.therm_in_table[i] = true;
		}
		s.therm_dc[THERM_BATT] = tb;
		s.therm_dc[THERM_CHG] = tc;
		s.therm_dc[THERM_USB] = tu;
		w0 = nwr;
		why = mx_kick_check(&M, &s, g_now_ms);
		dead_ck = M.c49_dead;	/* the state the kick decision saw */
		/* AICL: the work runs while it re-queues; AICL_OK clear for @aicl runs */
		while (M.c49_aicl_run) {
			int n = aicl;

			reg[0xb2] = INT_OK_BATP | INT_OK_CHGIN | (n > 0 ? 0 : INT_OK_AICL);
			reg[0xb3] = s.dtls0;
			mx_aicl_work(&M.aicl.work);
			if (aicl > 0)
				aicl--;
		}
		printf("%d %d %d %d %d %d %d %d %d %lu %lu %d %d %d %d %d %d %llu|%s\n", !why, reg[0xc0], reg[0xb9],
		       reg[0xba], reg[0xbb], M.c49_dead, M.c49_unsafe, M.c49_tgt.type, M.c49_tgt.probe,
		       nwr - w0, nwr_bad, M.c49_aicl_ma, M.c49_tgt.in_ma, M.c49_tgt.cc_ma, M.t49_cv_drop,
		       M.c49_chg_limit, dead_ck, (unsigned long long)M.t49_expired_ms, why ? why : "-");
	}
	return 0;
}
"""
    cf = os.path.join(tmp, "c49.c")
    open(cf, "w").write(c)
    exe = os.path.join(tmp, "c49")
    r = subprocess.run(["cc", "-O1", "-Wall", "-Werror", "-Wno-unused-function", "-Wno-unused-variable",
                        "-Wno-unused-but-set-variable", "-o", exe, cf], capture_output=True, text=True)
    if r.returncode:
        sys.exit("chg49-test: build failed\n" + r.stderr[:4000])
    return exe


# ---- 4.9 model of the currents (sec_battery.c, max77705_charger.c, crownlte DT)
T_NONE, T_PROBE, T_USB, T_CDP, T_TA, T_TIMEOUT, T_HV = "none", "probe", "USB", "CDP", "TA", "TIMEOUT", "9V_TA"
CABLE_INFO = {T_USB: (475, 550), T_CDP: (1500, 1500), T_TA: (1800, 2100), T_TIMEOUT: (500, 500),
              T_HV: (1650, 2850)}


def ilim_code(ma):
    ma = min(ma, 3200)
    return 0 if ma < 100 else ma // 25 - 1


def cc_code(ma):
    ma = min(ma, 3150)
    return 0 if ma < 100 else ma // 50


def ilim_ma(code):
    code &= 0x7f
    return 100 if code <= 3 else 3200 if code >= 0x7f else (code + 1) * 25


def cc_ma(code):
    code &= 0x3f
    return 100 if code <= 2 else code * 50


def cv_code(mv):
    return (mv - 4000) // 50 if mv <= 4200 else (mv - 4200) // 10 + 4


def muic49(kind, hv_samples, hv_en, cur_en):
    """4.9 max77705-muic.c: attached_dev from BC_STATUS (CHGTYP, PRCHGTYP,
    DCDTMO), sec_bat_cable_check(); a PD contract is 4.9's PDIC (not
    reproduced: probe values), wireless (G-WPC: probe values)"""
    cable, bc, cc0, pd1, vbyp = KIND[kind]
    if cable == NONE:
        return T_NONE
    if cable == WL or (pd1 & 0x10) or not cur_en:
        return T_PROBE
    if hv_samples >= 2:
        return T_HV if hv_en else T_PROBE
    chgtyp, pr, dcd = bc & 3, (bc >> 3) & 7, bc & 4
    if chgtyp == 1:                     # CHGTYP_USB
        if dcd:
            return T_TIMEOUT            # CHGTYP_TIMEOUT_OPEN
        return T_TA if 1 <= pr <= 5 else T_USB
    if chgtyp == 2:
        return T_TA if 1 <= pr <= 5 else T_CDP
    if chgtyp == 3:
        return T_TA
    return T_TIMEOUT


class Cur49:
    """battery->{chg_limit (wired), max_charge_power, aicl_current} and
    sec_bat_set_charging_current()"""

    def __init__(self):
        self.typ = None
        self.chg_limit = False
        self.max_mw = 0
        self.aicl = 0
        self.last = None                # the values 4.9 last programmed
        self.last_siop = self.last_aicl = None

    def new_type(self, typ):
        if typ != self.typ:             # cable_work / set_rp_current: reset
            self.typ = typ
            self.chg_limit = False
            self.max_mw = 0
            self.aicl = 0
            return True
        return False

    def table(self, kind):
        tin, tcc = CABLE_INFO[self.typ]
        cc0 = KIND[kind][2]
        if self.typ in (T_USB, T_TA) and (cc0 & 7) == 1:   # sec_bat_set_rp_current()
            lvl = (cc0 >> 4) & 3
            if lvl == 3:
                tin, tcc = 3000, 2850   # RP_CURRENT_RP3, max_charging_current
            elif lvl == 2:
                tin, tcc = 1500, 1500   # RP_CURRENT_RP2
        return tin, tcc

    def currents(self, b, kind, tc):
        tin, tcc = self.table(kind)
        vin = 9 if self.typ == T_HV else 5
        inp = self.aicl or tin
        cc = tcc
        if b.mix_limit:
            inp = min(4350 * 450 // (vin * 90) // 10, 450)
        elif b.siop >= 100:
            hvw = self.typ == T_HV
            pw = self.max_mw >= 14500
            if not self.chg_limit and hvw and tc >= 460:
                inp, cc, self.chg_limit = 1000, 1700, True
            elif not self.chg_limit and pw and tc >= 460:
                inp, cc, self.chg_limit = 1800, 2100, True
            elif self.chg_limit and (hvw or pw):
                if tc <= 440:
                    inp, cc, self.chg_limit = tin, tcc, False
                else:
                    inp, cc = 1000, 1700
        if b.siop < 100:
            cc = min(cc, 1800)
            inp = min(inp, 500 if self.typ == T_HV else 1200)
        if b.current_event & k49.LOW_SW:
            cc = min(cc, 950)
        elif b.current_event & k49.HIGH_SW:
            cc = min(cc, 1400)
        elif b.current_event & k49.LOW_TEMP:
            cc = min(cc, 950)
        self.max_mw = max(self.max_mw, vin * inp)
        return inp, cc


def P(t, tb, tc=None, tu=None, kind=K_SDP, v=3900, cap=60, dtls=1, iavg=300, lcd=0, siop=100, aicl=0,
      bi=1, inj=0):
    return dict(t=t, tb=tb, tc=tb if tc is None else tc, tu=tb if tu is None else tu, kind=kind, v=v,
                cap=cap, dtls=dtls, iavg=iavg, lcd=lcd, siop=siop, aicl=aicl, bi=bi, inj=inj)


def seqt(points, t0=1000):
    return [P(t0 + 10 * i, **k) for i, k in enumerate(points)]


def run(exe, seqs):
    """seqs: (cur, hv, cv, [poll dicts]). Returns (bad, records)"""
    lines = []
    for cur, hv, cv, seq in seqs:
        lines.append(" ".join(["0"] * 18 + [str(int(cur)), str(int(hv)), str(int(cv))]))
        for p in seq:
            cable, bc, cc0, pd1, vbyp = KIND[p["kind"]]
            lines.append(" ".join(str(int(x)) for x in (
                p["t"], p["tb"], p["tc"], p["tu"], cable, bc, cc0, pd1, vbyp, p["v"], p["cap"], p["dtls"],
                p["iavg"], p["lcd"], p["siop"], p["aicl"], p["bi"], p["inj"], 0, 0, 0)))
    out = subprocess.run([exe], input="\n".join(lines) + "\n", capture_output=True, text=True,
                         check=True).stdout.splitlines()
    bad, recs, oi = [], [], 0
    for cur, hv, cv, seq in seqs:
        b = Sec49(True)                 # G-CHG-RESTART open (live), the driver gate is irrelevant here
        c = Cur49()
        prev_regs = (P09, P02, P03, P04)
        prev_in, prev_cc = ilim_ma(P09), cc_ma(P02)
        hv_samples = 0
        hv_seen = dead = unsafe = ext_pending = False
        for i, p in enumerate(seq):
            o, why = out[oi].split("|", 1)
            oi += 1
            f = [int(x) for x in o.split()]
            kick, r09, r02, r03, r04, ddead, dunsafe, dtype, dprobe, nw, nbad, daicl = f[:12]
            dead_ck, exp_ms = f[16], f[17]
            regs = (r09, r02, r03, r04)
            recs.append((p, kick, regs, why, nw))
            cable, bc, cc0, pd1, vbyp = KIND[p["kind"]]
            if p["inj"] & INJ_USBC and cable not in (NONE, WL):
                # an unreadable USB-C status: the driver holds this poll; the
                # model holds too (no type change, no new 4.9 currents)
                pass
            hv_samples = min(hv_samples + 1, 2) if cable not in (NONE, WL) and vbyp > 7500 else 0
            b.siop = p["siop"]
            wl = cable == WL
            if p["inj"] & INJ_EXT09:
                prev_in = ilim_ma(EXT09)        # what this poll's sample reads
            # the 4.9 policy poll on the previous poll's programmed values
            dcable = k49.NONE if cable == NONE else (k49.WL if wl else k49.USB)
            r = b.poll(p["t"], p["tb"], p["tc"], p["tu"], dcable, p["v"], p["v"], 500 if wl else prev_in,
                       prev_cc, b.float_voltage if cv else 4350, p["dtls"], p["iavg"], p["cap"], p["lcd"])
            # the 4.9 safety timer (siop_level != 100 stops it while the screen is on);
            # the model's timer is 5 V only: not compared after a 9 V input
            hv_seen = hv_seen or vbyp > 7500
            # (after a failed fallback the driver no longer runs the policy, as after kick_dead)
            if r is not None and not hv_seen and not unsafe and exp_ms != b.expired_time:
                bad.append((p, "safety timer: driver %d ms, 4.9 %d ms" % (exp_ms, b.expired_time)))
            if p["inj"] & INJ_USBC and cable not in (NONE, WL):
                exp = None
            else:
                typ = muic49(p["kind"], hv_samples, hv, cur)
                changed = c.new_type(typ)
                if typ in (T_NONE, T_PROBE) or not cur:
                    exp = (P09, P02, P03)
                    c.last = None
                elif changed or b.cont_ran or c.last is None or b.siop != c.last_siop or \
                        c.aicl != c.last_aicl:
                    # 4.9 sec_bat_set_charging_current(): continue_monitor,
                    # cable_work, siop work, the AICL notify
                    inp, ccm = c.currents(b, p["kind"], p["tc"])
                    c.last = exp = (ilim_code(inp), cc_code(ccm), 1)     # topoff 200 mA
                    c.last_siop, c.last_aicl = b.siop, c.aicl
                else:
                    exp = c.last
            exp_cv = cv_code(b.float_voltage) if cv else P04
            # 4.9 charges (sec_bat_set_charge() CHARGING, health GOOD): raises allowed
            allow49 = r is not None and b.health == "GOOD" and b.status != "NOT_CHARGING" and \
                (not b.charging_block or (b.charging_mode == "NONE" and not b.swelling_mode and not b.gate))
            # the kick: with the CV written before the check (G-CHG-CV), the top-up passes R3-S2
            if r is None:
                on = False
            else:
                q = exp if exp is not None else regs[:3]
                on = b.result(wl, cc_ma(q[1]) if cur else cc_ma(P02),
                              b.float_voltage if cv else 4350,
                              500 if wl else ilim_ma(q[0]) if cur else ilim_ma(P09))[0]
            if not p["bi"]:
                # the kick's own battery/input checks fail (not a 4.9 state):
                # no kick, and chg-49 raises nothing
                on = allow49 = False
            # 4.9's AICL (max77705_aicl_isr_work(), wired, not HV): from the
            # limit just programmed, 100 mA per 100 ms while AICL_OK is clear,
            # not below 300 mA
            a_exp = None
            if cur and not dead and p["aicl"] and exp is not None and allow49 and \
                    c.typ not in (T_PROBE, T_NONE, T_HV) and not (p["inj"] & (INJ_WFAIL | INJ_RBBAD)):
                a = ilim_ma(exp[0])
                if a > 300:
                    for _ in range(p["aicl"]):
                        a = ilim_ma(ilim_code(max(a - 100, 300)))
                        if a <= 300:
                            break
                    a_exp = a
            if nbad:
                bad.append((p, "a write the real mx_chg49_write() refuses"))
            if (cur or cv) and p["inj"] & (INJ_WFAIL | INJ_RBBAD) and nw:
                dead = True             # the first write of the poll failed
            # CNFG_09 changed behind the driver: the kick's register check stops
            # the kick; the first CNFG_09 write the driver tries finds it
            # changed and falls back
            if p["inj"] & INJ_EXT09 and cur and not dead and not unsafe:
                ext_pending = True
            ext_hold = False
            if ext_pending and not dead:
                w09 = None if exp is None else exp[0]
                if w09 is not None and w09 != EXT09 and (allow49 or cable == NONE or w09 < EXT09):
                    dead = True
                    ext_pending = False
                else:
                    ext_hold = True
                    on = False
            if dead:
                ext_pending = False
            if bool(ddead) != dead:
                bad.append((p, "fallback state: driver dead %d, expected %d" % (ddead, dead)))
                dead = bool(ddead)
            if dunsafe and not unsafe and not (dead and p["inj"] & INJ_FBFAIL):
                bad.append((p, "no kick for the boot without an injected fallback failure"))
            # a fallback that failed in the AICL work (after this poll's kick)
            # stops the kick from the next poll on
            new_unsafe = bool(dunsafe) and not unsafe
            unsafe = unsafe or bool(dunsafe)
            # int14's kick decision on the probe values (gates closed, fallen back)
            on_probe = r is not None and p["bi"] and \
                b.result(wl, cc_ma(P02), 4350, 500 if wl else ilim_ma(P09))[0]
            if not cur and not cv:
                if nw or regs != (P09, P02, P03, P04):
                    bad.append((p, "gates closed: %d writes, regs %s" % (nw, regs)))
                if bool(kick) != bool(on_probe):
                    bad.append((p, "gates closed: driver %s, int14 %s (%s)" % (kick, on_probe, why)))
            elif unsafe:
                if kick and not (new_unsafe and p["aicl"]):
                    bad.append((p, "fallback failed: the driver still kicks (%s)" % why))
            elif dead:
                want = (P09, P02, P03, P04)
                if regs != want:
                    bad.append((p, "fell back: regs %s, want the probe values %s" % (
                        ["%02x" % x for x in regs], ["%02x" % x for x in want])))
                # a fallback in this poll's AICL work came after the kick
                if (dead_ck or not p["aicl"]) and bool(kick) != bool(on_probe):
                    bad.append((p, "fell back: driver %s, int14 %s (%s)" % (kick, on_probe, why)))
            elif ext_hold:
                if kick:
                    bad.append((p, "CNFG_09 changed outside the driver: the driver still kicks (%s)" % why))
            elif exp is not None:
                want = (exp[0] if cur else P09, exp[1] if cur else P02, exp[2] if cur else P03, exp_cv)
                if cable == NONE:
                    if regs != (P09, P02, P03, P04 if cv else P04):
                        bad.append((p, "unplug: regs %s, want the probe values" % (["%02x" % x for x in regs],)))
                elif on or allow49:
                    aw = want
                    if a_exp is not None:
                        aw = (ilim_code(a_exp),) + want[1:]
                    if bool(kick) != bool(on) or regs != aw:
                        bad.append((p, "4.9 charges at %s (kick %s): driver %s regs %s (%s)" % (
                            ["%02x" % x for x in aw], on, "kicks" if kick else "stops",
                            ["%02x" % x for x in regs], why)))
                else:
                    if kick:
                        bad.append((p, "4.9 has charging off: the driver kicks"))
                    up = [n for n, (a, z) in enumerate(zip(prev_regs, regs))
                          if ((z & (0x7f, 0x3f, 0x07, 0x3f)[n]) > (a & (0x7f, 0x3f, 0x07, 0x3f)[n]))]
                    if up:
                        bad.append((p, "4.9 has charging off: fields %s went up %s -> %s (%s)" % (
                            up, ["%02x" % x for x in prev_regs], ["%02x" % x for x in regs], why)))
            if a_exp is not None and not dead:
                if daicl != a_exp:
                    bad.append((p, "AICL: driver aicl %d mA, 4.9 %d mA" % (daicl, a_exp)))
                c.aicl = a_exp          # POWER_SUPPLY_EXT_PROP_AICL_CURRENT
                c.max_mw = 5 * a_exp
            prev_regs = regs
            prev_in, prev_cc = ilim_ma(regs[0]), cc_ma(regs[1])
    return bad, recs


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", default=".")
    ap.add_argument("--seqs", type=int, default=1500)
    ap.add_argument("--polls", type=int, default=300)
    ap.add_argument("--seed", type=int, default=49)
    a = ap.parse_args()
    fails = 0
    with tempfile.TemporaryDirectory() as tmp:
        exe = build(a.src, tmp)

        def check(name, seq, post=None, gates=((1, 0, 1), (1, 1, 1), (1, 0, 0), (0, 0, 1), (0, 0, 0))):
            nonlocal fails
            errs = []
            for cur, hv, cv in gates:
                bad, recs = run(exe, [(cur, hv, cv, seq)])
                if bad:
                    errs.append("cur %d hv %d cv %d: %s" % (cur, hv, cv, [(x[0]["t"], x[1]) for x in bad[:3]]))
                if post and (cur, hv, cv) == gates[0]:
                    e = post(recs)
                    if e:
                        errs.append(e)
            print("%s %s" % ("FAIL" if errs else "PASS", name))
            for e in errs:
                print("  " + e)
            fails += bool(errs)

        def regs_at(i, want):
            def post(recs):
                got = recs[i][2]
                return None if got == want else "poll %d: regs %s, want %s" % (
                    i, ["%02x" % x for x in got], ["%02x" % x for x in want])
            return post

        N = 6
        check("SDP: 4.9 USB 475/550 mA, topoff 200 mA, CV 4350",
              seqt([dict(tb=300, kind=K_SDP)] * N), regs_at(2, (0x12, 0x0b, 0x01, 0x13)))
        check("CDP: 1500/1500 mA", seqt([dict(tb=300, kind=K_CDP)] * N),
              regs_at(2, (0x3b, 0x1e, 0x01, 0x13)))
        check("DCP: 1800/2100 mA", seqt([dict(tb=300, kind=K_DCP)] * N),
              regs_at(2, (0x47, 0x2a, 0x01, 0x13)))
        check("DCP with USB-C Rp 3.0 A: 3000/2850 mA (4.9 sec_bat_set_rp_current)",
              seqt([dict(tb=300, kind=K_DCP_RP3)] * N), regs_at(2, (0x77, 0x39, 0x01, 0x13)))
        check("DCP with Rp 1.5 A: 1500/1500 mA", seqt([dict(tb=300, kind=K_DCP_RP2)] * N),
              regs_at(2, (0x3b, 0x1e, 0x01, 0x13)))
        check("SDP with Rp 3.0 A: 3000/2850 mA", seqt([dict(tb=300, kind=K_SDP_RP3)] * N),
              regs_at(2, (0x77, 0x39, 0x01, 0x13)))
        check("SDP + Samsung 2 A PRCHGTYP: 4.9 UNOFFICIAL TA 1800/2100", seqt([dict(tb=300, kind=K_PRCHG)] * N),
              regs_at(2, (0x47, 0x2a, 0x01, 0x13)))
        check("CDP + Apple 2 A PRCHGTYP: UNOFFICIAL TA", seqt([dict(tb=300, kind=K_CDP_PR)] * N),
              regs_at(2, (0x47, 0x2a, 0x01, 0x13)))
        check("SDP with a DCD timeout: 4.9 TIMEOUT 500/500", seqt([dict(tb=300, kind=K_DCDTMO)] * N),
              regs_at(2, (0x13, 0x0a, 0x01, 0x13)))
        check("VBUS without a BC1.2 result: TIMEOUT 500/500", seqt([dict(tb=300, kind=K_NOBC)] * N),
              regs_at(2, (0x13, 0x0a, 0x01, 0x13)))
        check("PD contract: probe values (4.9 PDIC needs the PDO list)", seqt([dict(tb=300, kind=K_PD)] * N),
              regs_at(2, (P09, P02, P03, P04)))
        check("9 V input without the sub-switch: probe values; with it 1650/2850",
              seqt([dict(tb=300, kind=K_HV)] * N), regs_at(3, (P09, P02, P03, P04)))
        check("9 V input with the sub-switch: 1650/2850 mA from the 2nd sample",
              seqt([dict(tb=300, kind=K_HV)] * N), regs_at(3, (0x41, 0x39, 0x01, 0x13)),
              gates=((1, 1, 1), (1, 0, 1)))
        check("9 V input, charger NTC 47.0 C: 1000/1700 until <= 44.0 C",
              seqt([dict(tb=300, tc=470, kind=K_HV)] * 5 + [dict(tb=300, tc=450, kind=K_HV)] * 3 +
                   [dict(tb=300, tc=440, kind=K_HV)] * 3), regs_at(6, (0x27, 0x22, 0x01, 0x13)),
              gates=((1, 1, 1), (1, 1, 0)))
        check("Rp 3.0 A DCP, charger NTC 47.0 C: 4.9 1800/2100 at the trigger, 1000/1700 after, back at 44.0 C",
              seqt([dict(tb=300, tc=300, kind=K_DCP_RP3)] * 3 + [dict(tb=300, tc=470, kind=K_DCP_RP3)] * 4 +
                   [dict(tb=300, tc=440, kind=K_DCP_RP3)] * 3), regs_at(6, (0x27, 0x22, 0x01, 0x13)))
        check("DCP, charger NTC 47.0 C (9 W connection): no charger-NTC limit (4.9: HV or >= 14.5 W only)",
              seqt([dict(tb=300, tc=470, kind=K_DCP)] * N), regs_at(4, (0x47, 0x2a, 0x01, 0x13)))
        check("mix: batt 43.0 C, charger 51.0 C: input 435 mA (CNFG_09 425 mA) until batt <= 39.0 C",
              seqt([dict(tb=300, tc=300, kind=K_DCP)] * 3 + [dict(tb=430, tc=510, kind=K_DCP, v=4100)] * 4 +
                   [dict(tb=380, tc=480, kind=K_DCP)] * 4), regs_at(5, (0x10, 0x1c, 0x01, 0x13)))
        check("siop_level 50 on a DCP: cc 1800, input 1200 (4.9 siop limits)",
              seqt([dict(tb=300, kind=K_DCP, siop=50)] * N), regs_at(3, (0x2f, 0x24, 0x01, 0x13)))
        check("cold tier 12.0 C on a DCP: cc 950", seqt([dict(tb=120, kind=K_DCP)] * N),
              regs_at(4, (0x47, 0x13, 0x01, 0x13)))
        check("high swelling 42.0 C, VCELL 3950: CV 4150 then 1400 mA top-up; 38.0 C: CV 4350, 2100 mA",
              seqt([dict(tb=300, kind=K_DCP)] * 3 + [dict(tb=420, kind=K_DCP, v=3950)] * 6 +
                   [dict(tb=380, kind=K_DCP)] * 4), regs_at(8, (0x47, 0x1c, 0x01, 0x03)))
        check("high swelling top-up then overheat 51.0 C: CV stays 4150 (no raise while off), recovery 4350",
              seqt([dict(tb=300, kind=K_DCP)] * 3 + [dict(tb=420, kind=K_DCP, v=3950)] * 6 +
                   [dict(tb=510, tc=400, kind=K_DCP, v=3950)] * 6 + [dict(tb=350, kind=K_DCP)] * 6),
              regs_at(14, (0x47, 0x1c, 0x01, 0x03)))
        check("low swelling 4.0 C top-up: CV 4150, 950 mA; unplug: probe values and CV 4350",
              seqt([dict(tb=300, kind=K_DCP)] * 3 + [dict(tb=40, kind=K_DCP, v=3950)] * 6 +
                   [dict(tb=40, kind=K_NONE, v=3950)] * 3), regs_at(10, (P09, P02, P03, 0x13)))
        check("overheat 51.0 C on an SDP, then a DCP plugged in hot: nothing raised until 45.0 C",
              seqt([dict(tb=300, kind=K_SDP)] * 3 + [dict(tb=510, kind=K_SDP)] * 4 +
                   [dict(tb=510, kind=K_NONE)] * 2 + [dict(tb=510, kind=K_DCP)] * 4 +
                   [dict(tb=440, kind=K_DCP)] * 4))
        check("USB connector 81.0 C on a DCP: OVERHEATLIMIT, nothing raised; recovery 4.9 values",
              seqt([dict(tb=300, tu=300, kind=K_DCP)] * 3 + [dict(tb=300, tu=810, kind=K_DCP)] * 4 +
                   [dict(tb=300, tu=700, kind=K_DCP)] * 4))
        check("AICL: 5 steps of AICL on a DCP: 1800 -> 1300 mA, kept until unplug",
              seqt([dict(tb=300, kind=K_DCP)] * 3 + [dict(tb=300, kind=K_DCP, aicl=5)] +
                   [dict(tb=300, kind=K_DCP)] * 3 + [dict(tb=300, kind=K_NONE)] + [dict(tb=300, kind=K_DCP)] * 3),
              regs_at(5, (0x33, 0x2a, 0x01, 0x13)))
        check("AICL down to the 300 mA floor", seqt([dict(tb=300, kind=K_SDP)] * 3 +
                                                    [dict(tb=300, kind=K_SDP, aicl=9)] + [dict(tb=300, kind=K_SDP)] * 2),
              regs_at(4, (0x0b, 0x0b, 0x01, 0x13)))
        check("a write fails: the probe values, the kick goes on as int14",
              seqt([dict(tb=300, kind=K_DCP)] * 3 + [dict(tb=380, kind=K_DCP, inj=INJ_WFAIL)] * 0 +
                   [dict(tb=300, kind=K_SDP, inj=INJ_WFAIL)] + [dict(tb=300, kind=K_DCP)] * 4),
              gates=((1, 0, 1),))
        check("a read-back mismatch: the probe values for the rest of the boot",
              seqt([dict(tb=300, kind=K_SDP)] + [dict(tb=300, kind=K_DCP, inj=INJ_RBBAD)] + [dict(tb=300, kind=K_DCP)] * 4),
              gates=((1, 0, 1), (1, 0, 0)))
        check("the fallback fails too: no kick for the rest of the boot",
              seqt([dict(tb=300, kind=K_SDP)] + [dict(tb=300, kind=K_DCP, inj=INJ_RBBAD | INJ_FBFAIL)] +
                   [dict(tb=300, kind=K_DCP)] * 4), gates=((1, 0, 1),))
        check("CNFG_09 changed outside the driver while charging: the probe values, kick as int14",
              seqt([dict(tb=300, kind=K_DCP)] * 4 + [dict(tb=300, kind=K_DCP, inj=INJ_EXT09)] +
                   [dict(tb=300, kind=K_DCP)] * 4), regs_at(6, (P09, P02, P03, P04)),
              gates=((1, 0, 1), (1, 0, 0)))
        check("CNFG_09 changed outside the driver during an overheat: no kick, fallback at the recovery",
              seqt([dict(tb=300, kind=K_DCP)] * 3 + [dict(tb=510, tc=400, kind=K_DCP)] * 3 +
                   [dict(tb=510, tc=400, kind=K_DCP, inj=INJ_EXT09)] + [dict(tb=510, tc=400, kind=K_DCP)] * 3 +
                   [dict(tb=400, tc=400, kind=K_DCP)] * 6), regs_at(15, (P09, P02, P03, P04)),
              gates=((1, 0, 1), (1, 0, 0)))
        check("USB-C status unreadable for one poll in the charger-NTC limit: nothing reset or raised",
              seqt([dict(tb=300, tc=300, kind=K_DCP_RP3)] * 3 + [dict(tb=300, tc=470, kind=K_DCP_RP3)] * 3 +
                   [dict(tb=300, tc=470, kind=K_DCP_RP3, inj=INJ_USBC)] + [dict(tb=300, tc=470, kind=K_DCP_RP3)] * 3))

        # random walks
        rng = random.Random(a.seed)
        seqs = []
        kinds = [K_NONE, K_SDP, K_CDP, K_DCP, K_DCP_RP3, K_DCP_RP2, K_SDP_RP3, K_PRCHG, K_DCDTMO, K_NOBC,
                 K_PD, K_WL, K_HV, K_SDP_RP2, K_CDP_PR, K_CDP_RP3]
        for n in range(a.seqs):
            cur, hv, cv = rng.choice(((1, 0, 1), (1, 1, 1), (1, 0, 0), (0, 0, 1), (0, 0, 0), (1, 1, 1)))
            t, tb, tc, tu, v, cap = 1000, rng.randint(0, 520), rng.randint(250, 520), 300, 3900, 60
            kind, siop = rng.choice(kinds[1:]), 100
            seq = []
            for i in range(rng.randint(10, a.polls)):
                t += 10
                tb = max(-50, min(560, tb + rng.choice((-15, -5, 0, 0, 5, 15))))
                tc = max(200, min(560, tc + rng.choice((-15, -5, 0, 0, 5, 15))))
                tu = max(200, min(850, tu + rng.choice((-30, 0, 0, 30)))) if rng.random() < 0.2 else tu
                v = max(3500, min(4380, v + rng.choice((-40, -10, 0, 10, 20))))
                cap = max(0, min(100, cap + rng.choice((-1, 0, 0, 1))))
                if rng.random() < 0.04:
                    kind = rng.choice(kinds)
                if rng.random() < 0.02:
                    siop = rng.choice((100, 100, 70, 50, 10, 0))
                inj = 0
                if rng.random() < 0.003:
                    inj = rng.choice((INJ_WFAIL, INJ_RBBAD, INJ_RBBAD | INJ_FBFAIL))
                elif rng.random() < 0.01:
                    inj = INJ_USBC
                elif cur and rng.random() < 0.002:
                    inj = INJ_EXT09
                dtls = 4 if (v >= 4300 and cap >= 100 and rng.random() < 0.5) else rng.choice((1, 1, 2))
                seq.append(P(t, tb, tc, tu, kind=kind, v=v, cap=cap, dtls=dtls,
                             iavg=rng.choice((300, 100, -50)), lcd=rng.choice((0, 1)), siop=siop,
                             aicl=rng.choice((0,) * 40 + (1, 3, 12)), inj=inj,
                             bi=0 if rng.random() < 0.03 else 1))
            seqs.append((cur, hv, cv, seq))
        bad, recs = run(exe, seqs)
        polls = sum(len(s[3]) for s in seqs)
        nkick = sum(1 for r in recs if r[1])
        nwr = sum(r[4] for r in recs)
        print("%s random: %d sequences, %d polls, %d kicks, %d chg-49 writes, %d mismatches" %
              ("PASS" if not bad else "FAIL", len(seqs), polls, nkick, nwr, len(bad)))
        for p, why in bad[:10]:
            print("  mismatch at %s: %s" % (p, why))
        fails += bool(bad)
        if not nwr:
            fails += 1
            print("FAIL random walks wrote nothing")
    print("chg49-test: %s" % ("PASS" if not fails else "FAIL (%d)" % fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
