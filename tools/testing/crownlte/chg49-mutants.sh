#!/bin/bash
# chg49-test mutants (G-CHG-CURRENT / G-CHG-CV, fix round 1): each must FAIL
set -u
W=${MUT_DIR:-/mnt/ssd/chg49-tools/mut}
mkdir -p $W/drivers/power/supply
F=${SRC:-/mnt/ssd/chg49}/drivers/power/supply/max77705-ro-battery.c
T=${SRC:-/mnt/ssd/chg49}/tools/testing/crownlte/chg49-test.py
caught=0; total=0
m() {
	total=$((total + 1))
	python3 - "$F" "$W/drivers/power/supply/max77705-ro-battery.c" "$2" "$3" "${4-}" "${5-}" <<'EOF'
import sys
src, dst = sys.argv[1:3]
pairs = [p for p in ((sys.argv[3], sys.argv[4]), (sys.argv[5], sys.argv[6])) if p[0]]
s = open(src).read()
for old, new in pairs:		# one or two replacements per mutant
    if s.count(old) != 1:
        sys.exit("mutation anchor count %d: %s" % (s.count(old), old))
    s = s.replace(old, new)
open(dst, "w").write(s)
EOF
	if [ $? -ne 0 ]; then echo "MUT $1: NOT APPLIED"; return; fi
	if python3 -I $T --src $W --seqs ${MUT_SEQS:-300} --polls ${MUT_POLLS:-150} > $W/log 2>&1; then
		echo "MUT $1: NOT caught"
	else
		caught=$((caught + 1))
		echo "MUT $1: caught ($(grep -c '^FAIL\|^  ' $W/log) lines; $(grep -m1 '^FAIL' $W/log | cut -c1-90))"
	fi
}
# the owner rule: no current increase while 4.9 has charging off / the kick's checks fail
m raise-while-4.9-off '		mx_chg49_step(m, s, tc, false);' '		mx_chg49_step(m, s, tc, true);'
m raise-without-batt-checks '	mx_chg49_step(m, s, tc, !why);' '	mx_chg49_step(m, s, tc, true);'
m apply-ignores-raise-flag '		if (want > cur && !raise) {' '		if (0) {'
# the float voltage
m cv-kept-at-swelling-end '			m->t49_cv_drop = false;	/* chg-49: :1615-1618 normal float voltage */' ''
m cv-kept-at-recovery '			m->t49_cv_drop = false;	/* chg-49: :2096-2100 "restore 4.4V float voltage" */' ''
m cv-kept-at-detach '			m->t49_cv_drop = false;	/* chg-49: :3914-3920 float voltage restored */' ''
m cv-not-dropped-for-top-up '			m->t49_cv_drop = true;	/* chg-49: :1629-1632 drop float voltage first */' ''
# unplug, type and Rp changes
m unplug-keeps-raised '	raise = !unknown && !sag && !uv && (allow || type == C49_NONE);' '	raise = !unknown && !sag && !uv && allow;'
m unplug-not-confirmed '	} else if (type == C49_NONE && (s->bc < 0 || (s->bc & BC_VBUSDET))) {' '	} else if (0) {'
m type-change-keeps-aicl '			m->c49_aicl_ma = 0;
			m->c49_aicl_run = false;
			m->c49_max_mw = 0;
			m->c49_chg_limit = false;' '			m->c49_aicl_run = false;
			m->c49_max_mw = 0;
			m->c49_chg_limit = false;'
m type-change-keeps-chg-limit '			m->c49_chg_limit = false;
			m->c49_last_type = type;' '			m->c49_last_type = type;'
m s4-rp-change-ignored '		} else if (rp != m->c49_last_rp) {' '		} else if (0) {'
# S1: verification before anything is applied
m s1-no-verify '	reg = mx_chg49_verify(m, s);' '	reg = 0;'
m s1-old-sample-overwrite '	reg = mx_chg49_verify(m, s);' '	reg = 0;' '	m->c49_appl = t;' '	m->c49_appl = t;
	s->cnfg02 = m->c49_exp02; s->cnfg03 = m->c49_exp03; s->cnfg04 = m->c49_exp04;'
m no-readback-check '	if (rb != want)
			return "read-back is not the value written";' ''
m no-expected-check '	if (old != *exp)
		return "register changed outside this driver";' ''
# S2: the fallback
m s2-fallback-old-probe-restore '			if ((v & mask) > cap) {' '			if ((v & mask) != cap) {' '				cap = min(probe & mask, cv.cv_code);' '				cap = probe & mask;'
m s2-fallback-no-cap '			      min(mx_c49_code(&cons, r), mx_c49_code(&m->c49_tgt, r));' '			      probe & mask;' '			if ((v & mask) > cap) {' '			if ((v & mask) != cap) {'
m s2-fallback-accepts-foreign-bits '		if ((v & ~mask) != (probe & ~mask) || (!armed && v != probe)) {' '		if (!armed && v != probe) {'
m s2-unsafe-no-chg-off '	if (!m->restart_en) {
		dev_err(m->dev, "chg-49: no safe charger state could be verified' '	if (1) {
		dev_err(m->dev, "chg-49: no safe charger state could be verified'
m s2-unsafe-kicks-same-poll '	if (m->c49_unsafe)
		return "chg-49 fallback failed: charger settings not known good (no kick for the boot)";

	if (!(s->cnfg00' '	if (!(s->cnfg00'
m s2-dead-raises '		t.in_code = min(t.in_code, cons.in_code);
		raise = false;' '		t.in_code = min(t.in_code, cons.in_code);'
# int15 R1: the safety stop's CNFG_00 read-modify-write holds the shared lock
m int15-safety-stop-unlocked '	exynos9810_max77705_chg_cnfg00_lock();
	if (mx_read_u8(m, MX_ADDR_CHG, CHG_REG_CNFG_00, &v) || !(want & MX_RESTART_CHG) ||' '	if (mx_read_u8(m, MX_ADDR_CHG, CHG_REG_CNFG_00, &v) || !(want & MX_RESTART_CHG) ||' '	exynos9810_max77705_chg_cnfg00_unlock();
	if (st == 1) {' '	if (st == 1) {'
# S3: an unreadable USB-C status
m s3-unknown-keeps-target '		mx_c49_cons(m, &t);
		mx_c49_cv(m, &t);
		t.type = C49_UNKNOWN;' '		t = m->c49_tgt;
		mx_c49_cv(m, &t);'
m s3-unknown-raises '	raise = !unknown && !sag && !uv && (allow || type == C49_NONE);' '	raise = !sag && !uv && (allow || type == C49_NONE);'
# S5: a sagging source
m s5-sag-is-unplug '	if (type == C49_NONE && mx_c49_sagging(s)) {' '	if (0) {'
m s5-uv-early-return '	if (type != C49_NONE && type != C49_UNKNOWN && s->in_fault && !uv) {' '	if (type != C49_NONE && type != C49_UNKNOWN && s->in_fault) {'
m s5-aicl-needs-valid-input '	present = chgin == IN_DTLS_VALID || (chgin == IN_DTLS_UV && vbus);' '	present = chgin == IN_DTLS_VALID;'
m s5-aicl-not-started-on-uv '	    (s->dtls0 & DTLS00_AUTOIBUS) && (allow || sag || uv) &&' '	    (s->dtls0 & DTLS00_AUTOIBUS) && allow &&'
# 4.9 tables and limits
m rp-ignored '	if (CC0_CCSTAT(s->cc0) != 1)
		return;' '	if (1)
		return;'
m rp-on-cdp '	case C49_CDP:
		*in = *cc = C49_CDP_CUR;
		return;' '	case C49_CDP:
		*in = *cc = C49_CDP_CUR;
		break;'
m dcd-timeout-ignored '		if (s->bc & BC_DCDTMO)' '		if (0)'
m prchgtyp-ignored '		return pr >= 1 && pr <= 5 ? C49_TA : C49_USB;' '		return C49_USB;'
m pd-as-ta '	if (s->pd1 & PD1_PSRDY)' '	if (0)'
m hv-without-sub-switch '(t->type == C49_HV && !m->c49_hv_en)' '(0)'
m mix-9v-formula '/ (vin * 90) / 10' '/ (9 * 90) / 10'
m mix-ignores-siop '	m->t49_mix = !wl && m->siop >= 100 &&' '	m->t49_mix = !wl &&'
m chg-limit-recovers-at-46 '			if (tc <= C49_CHG_HIGH_RECOV) {' '			if (tc < C49_CHG_HIGH_TEMP) {'
m chg-limit-only-hv '		} else if (!m->c49_chg_limit && pw && tc >= C49_CHG_HIGH_TEMP) {' '		} else if (0) {'
m siop-ignored '	if (m->siop < 100) {	/* sec_bat_get_charging_current_by_siop(), wired */' '	if (0) {'
m siop-no-stop-timer '	if (st == T49_ST_CHARGING && m->siop != 100)
		m->t49_stop_timer = true;' ''
m no-high-swelling-cap '		cc = min(cc, T49_SWELL_HIGH_CC_MA);' '		;'
m no-cold-tier-cap '	else if (m->t49_ev & T49_EV_LOW_TEMP)
		cc = min(cc, T49_SWELL_LOW_CC_MA);' ''
m topoff-400 '	t->to_code = c49_to_code(C49_TOPOFF);' '	t->to_code = c49_to_code(400);'
m cons-above-tables '	t->in_code = min_t(u8, p[CHG_REG_CNFG_09 - CHG_REG_CNFG_FIRST] & MX_C49_MASK_ILIM,
			   c49_ilim_code(C49_CONS_IN));' '	t->in_code = p[CHG_REG_CNFG_09 - CHG_REG_CNFG_FIRST] & MX_C49_MASK_ILIM;'
m recompute-every-poll '	} else if (m->t49_cont || m->c49_force || m->siop != m->c49_tgt_siop ||' '	} else if (1 || m->siop != m->c49_tgt_siop ||'
m aicl-no-floor '	nxt = max(cur - C49_AICL_STEP, C49_AICL_MIN);' '	nxt = cur - C49_AICL_STEP; if (nxt < 100) nxt = 100;'
m aicl-on-hv '	if ((!why || why == c49_deferred) && !t.cons && mx_c49_live(m) && t.type != C49_HV &&' '	if ((!why || why == c49_deferred) && !t.cons && mx_c49_live(m) &&' '	    m->c49_tgt.cons || m->c49_tgt.type == C49_HV)' '	    m->c49_tgt.cons)'
m aicl-ignored '	if ((ok & INT_OK_AICL) && chgin == IN_DTLS_VALID)
		goto out;' '	if (1)
		goto out;'
# the kick's register checks with the gate
m kick-compares-probe-cc '	if (!mx_cnfg00_ok(m, s->cnfg00) || s->cnfg02 != m->c49_exp02 ||' '	if (!mx_cnfg00_ok(m, s->cnfg00) || s->cnfg02 != m->chg_cfg0[CHG_REG_CNFG_02 - CHG_REG_CNFG_FIRST] ||'
m kick-cc-cap-1500 '(mx_c49_live(m) ? C49_MAX_CC : KICK_CC_MAX_MA)' 'KICK_CC_MAX_MA'
echo "mutants: $caught of $total caught"
rm -rf $W
