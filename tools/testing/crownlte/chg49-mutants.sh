#!/bin/bash
# chg49-test mutants (G-CHG-CURRENT / G-CHG-CV, fix rounds 1 and 2): each must FAIL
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
m no-readback-check '	} else if (rb != want) {
		why = "read-back is not the value written";
	} else {' '	} else {'
m no-expected-check '	if ((old ^ *exp) & mx_c49_own(m, reg)) {
		why = "register changed outside this driver";
		goto out;
	}
' ''
# S2: the fallback
m s2-fallback-old-probe-restore '			if ((v & mask) > cap) {' '			if ((v & mask) != cap) {' '			      r == MX_C49_REG_CNFG_04 ? min(probe & mask, cv.cv_code) :' '			      r == MX_C49_REG_CNFG_04 ? probe & mask :'
m s2-fallback-no-cap '			      min(mx_c49_code(&cons, r), mx_c49_code(&m->c49_tgt, r));
			if ((v & mask) > cap) {' '			      probe & mask;
			if ((v & mask) != cap) {'
m s2-fallback-accepts-foreign-bits '		if (((v ^ probe) & own & ~mask) || (!armed && ((v ^ probe) & own))) {' '		if (!armed && ((v ^ probe) & own)) {'
m s2-unsafe-no-chg-off '	if (!m->restart_en) {
		dev_err(m->dev, "chg-49: no safe charger state could be verified' '	if (1) {
		dev_err(m->dev, "chg-49: no safe charger state could be verified'
m s2-unsafe-kicks-same-poll '	if (m->c49_unsafe)
		return mx_chg49_recover(m, s, now);' ''
m s2-dead-raises '		t.in_code = min(t.in_code, cons.in_code);
		raise = false;' '		t.in_code = min(t.in_code, cons.in_code);'
# int15 R1: the safety stop's CNFG_00 read-modify-write holds the shared lock
m int15-safety-stop-unlocked '	exynos9810_max77705_chg_cnfg00_lock();
	if (mx_read_u8(m, MX_ADDR_CHG, CHG_REG_CNFG_00, &v)) {
		st = 1;
	} else if (v & MX_RESTART_CHG) {' '	if (mx_read_u8(m, MX_ADDR_CHG, CHG_REG_CNFG_00, &v)) {
		st = 1;
	} else if (v & MX_RESTART_CHG) {' '	exynos9810_max77705_chg_cnfg00_unlock();
	return st;
}

/*
 * The recovery'"'"'s one CHG-on' '	return st;
}

/*
 * The recovery'"'"'s one CHG-on'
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
m kick-compares-probe-cc '	    ((s->cnfg02 ^ m->c49_exp02) & mx_c49_own(m, MX_C49_REG_CNFG_02)) ||' '	    s->cnfg02 != m->chg_cfg0[CHG_REG_CNFG_02 - CHG_REG_CNFG_FIRST] ||'
m kick-cc-cap-1500 '(mx_c49_live(m) ? C49_MAX_CC : KICK_CC_MAX_MA)' 'KICK_CC_MAX_MA'
# fix round 2, Sol R2-S8: the AICL worker's failures
m r2-worker-ignores-write-failure '		mx_chg49_fail(m, NULL, MX_C49_REG_CNFG_09, why);' ''
m r2-fallback-without-safety-stop '	if (bad)
		mx_chg49_unsafe(m, bad, !sem);' ''
# fix round 2, Sol R2-S7: CNFG_02 / CNFG_00 shared with the USB-C boost
m r2-cnfg02-full-byte-verify '	if ((s->cnfg02 ^ m->c49_exp02) & mx_c49_own(m, MX_C49_REG_CNFG_02))
		return MX_C49_REG_CNFG_02;' '	if (s->cnfg02 != m->c49_exp02)
		return MX_C49_REG_CNFG_02;'
m r2-cnfg02-otg-bits-owned '	       MX_C49_OWN_02 : 0xff;' '	       0xff : 0xff;'
m r2-cnfg02-write-unlocked '	if (mx_c49_shared(reg))
		exynos9810_max77705_chg_cnfg00_lock();
	if (mx_read_u8(m, MX_ADDR_CHG, reg, &old)) {' '	if (mx_read_u8(m, MX_ADDR_CHG, reg, &old)) {' 'out:
	if (mx_c49_shared(reg))
		exynos9810_max77705_chg_cnfg00_unlock();' 'out:'
m r2-cnfg02-write-from-cache '	ret = mx_chg49_write(m->adap, reg, old, mask, field);' '	ret = mx_chg49_write(m->adap, reg, *exp, mask, field);'
m r2-safety-stop-not-field-only '	} else if (v & MX_RESTART_CHG) {' '	} else if ((v & MX_RESTART_CHG) && !(v & CNFG00_OTG_BOOST)) {'
m r2-boost-hands-off '	if (!mx_cnfg00_ok(m, s->cnfg00 & ~CNFG00_OTG_BOOST)) {' '	if (otg || !mx_cnfg00_ok(m, s->cnfg00)) {'
m r2-boost-raises '	if (otg)
		raise = false;	/* the boost is on: decreases only */' ''
m r2-cons-topoff-probe '	t->to_code = min_t(u8, p[CHG_REG_CNFG_03 - CHG_REG_CNFG_FIRST] & MX_C49_MASK_TO,
			   c49_to_code(C49_TOPOFF));' '	t->to_code = p[CHG_REG_CNFG_03 - CHG_REG_CNFG_FIRST] & MX_C49_MASK_TO;'
# fix round 2: the bounded recovery
m r2-transport-as-semantic '	if (!transport || !m->restart_en || m->c49_recovered >= C49_RECOV_BOOT)' '	if (1)'
m r2-semantic-as-transport '	bool sem = !mx_c49_transport(why);' '	bool sem = false;'
m r2-recovery-without-verify '		if (((v ^ probe) & own & ~mask) || (!armed && ((v ^ probe) & own)) ||
		    (armed && (v & mask) != (*exp & mask) &&
		     (try < 0 || (v & mask) != (try & mask)))) {' '		if (0) {'
m r2-recovery-accepts-foreign-field '		    (armed && (v & mask) != (*exp & mask) &&
		     (try < 0 || (v & mask) != (try & mask)))) {' '		    0) {'
m r2-recovery-no-lowering '		if ((*exp & mask) <= cap)
			continue;' '		continue;'
m r2-recovery-kicks-same-poll '	return "chg-49 recovered: kick from the next poll";' '	return NULL;'
m r2-recovery-unbounded '	if (sem || m->c49_recov_n >= C49_RECOV_TRIES) {' '	if (sem) {'
m r2-recovery-chg-on-unlocked '	exynos9810_max77705_chg_cnfg00_lock();
	if (mx_read_u8(m, MX_ADDR_CHG, CHG_REG_INT_OK, &ok) ||
	    mx_read_u8(m, MX_ADDR_CHG, CHG_REG_DTLS_00, &d0) ||
	    mx_read_u8(m, MX_ADDR_CHG, CHG_REG_CNFG_00, &v)) {' '	if (mx_read_u8(m, MX_ADDR_CHG, CHG_REG_INT_OK, &ok) ||
	    mx_read_u8(m, MX_ADDR_CHG, CHG_REG_DTLS_00, &d0) ||
	    mx_read_u8(m, MX_ADDR_CHG, CHG_REG_CNFG_00, &v)) {' '	exynos9810_max77705_chg_cnfg00_unlock();
	return st;
}

/*
 * No safe state could be verified' '	return st;
}

/*
 * No safe state could be verified'
m r2-no-chg-off-retry '	if (m->c49_unsafe && m->c49_off_retry)
		mx_chg49_retry_off(m);' ''
# fix round 2: the unbind
m r2-unbind-from-expected '		else if ((v & mask) > cap)' '		else if ((*mx_c49_exp(m, r) & mask) > cap)'
# fix round 3, Sol R3-S9: the recovery's CHG-on authorized as the kick
m r3-recovery-no-limit-check '	why = mx_kick_regs(m, &k, &lim);' '	why = NULL;'
m r3-recovery-limits-of-open-gates-only '	why = mx_kick_regs(m, &k, &lim);' '	why = m->c49_cv_en ? mx_kick_regs(m, &k, &lim) : NULL;'
m r3-chg-on-no-input-reread '	} else if (DTLS00_CHGIN(d0) == IN_DTLS_OV || DTLS00_WCIN(d0) == IN_DTLS_OV ||' '	} else if (0 && (DTLS00_CHGIN(d0) == IN_DTLS_OV || DTLS00_WCIN(d0) == IN_DTLS_OV ||' '		     ((ok & INT_OK_WCIN) && DTLS00_WCIN(d0) == IN_DTLS_VALID))) {' '		     ((ok & INT_OK_WCIN) && DTLS00_WCIN(d0) == IN_DTLS_VALID)))) {'
# fix round 3, Sol R3-S8: the worker verifies every managed register
m r3-worker-no-verify '			mx_chg49_fail(m, NULL, r, "register changed outside this driver");' ''
# fix round 3, Sol R3-S10: a boost on at probe
m r3-no-ref-init '	if (!(*p & CNFG00_OTG_BOOST))
		return;
	m->c00_boot = *p;' '	return;
	m->c00_boot = *p;'
m r3-pending-ignored '	if (m->c00_pending)
		return false;
	return cnfg00 == want ||' '	return cnfg00 == want ||'
m r3-ref-never-verified '	if (++m->c00_seen < 2)
		return;' '	if (1)
		return;'
m r3-ref-one-sample '	if (++m->c00_seen < 2)' '	if (++m->c00_seen < 1)'
m r3-ref-no-owed-chg-on '		*p |= MX_RESTART_CHG;
		m->chg_reinit = true;' '		;'
# fix rounds 4 and 5, Sol R4-S11, R5-S1/S3: unbind's CHG-on rule (G-CHG-RESTART's owed CHG-on)
m r4-unbind-chg-on-unconditional '	if (m->chg_on_ok)
		mx_chg_on_owed(m, "unbind");' '	mx_chg_on_owed(m, "unbind");'
m r4-unbind-chg-on-never-absent '	if (m->restart_off || m->chg_reinit)
		mx_chg_on_absent(m);' '	if (0)
		mx_chg_on_absent(m);'
m r5-unbind-absent-not-verified '	    (ok & (INT_OK_CHGIN | INT_OK_WCIN)) || DTLS00_CHGIN(d0) || DTLS00_WCIN(d0) ||
	    (bc & BC_VBUSDET)) {' '	    0) {'
m r5-unbind-absent-ok-bits-only '	    (ok & (INT_OK_CHGIN | INT_OK_WCIN)) || DTLS00_CHGIN(d0) || DTLS00_WCIN(d0) ||
	    (bc & BC_VBUSDET)) {' '	    (ok & (INT_OK_CHGIN | INT_OK_WCIN))) {'
m r5-unbind-absent-unlocked '	exynos9810_max77705_chg_cnfg00_lock();
	if (mx_read_u8(m, MX_ADDR_CHG, CHG_REG_INT_OK, &ok) ||
	    mx_read_u8(m, MX_ADDR_CHG, CHG_REG_DTLS_00, &d0) ||
	    mx_read_u8(m, MX_ADDR_USBC, USBC_REG_BC_STATUS, &bc) ||' '	if (mx_read_u8(m, MX_ADDR_CHG, CHG_REG_INT_OK, &ok) ||
	    mx_read_u8(m, MX_ADDR_CHG, CHG_REG_DTLS_00, &d0) ||
	    mx_read_u8(m, MX_ADDR_USBC, USBC_REG_BC_STATUS, &bc) ||' '	exynos9810_max77705_chg_cnfg00_unlock();
	if (st == 1) {' '	if (st == 1) {'
m r5-unbind-ignores-kick-fault '	if (m->kick_dead) {
		dev_warn(m->dev, "G-CHG-RESTART: CHG left cleared at unbind/shutdown: permanent kick fault' '	if (0) {
		dev_warn(m->dev, "G-CHG-RESTART: CHG left cleared at unbind/shutdown: permanent kick fault'
echo "mutants: $caught of $total caught"
