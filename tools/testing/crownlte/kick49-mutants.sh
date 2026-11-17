#!/bin/bash
# kick49-test mutants (int13-fix r3): each must FAIL
set -u
W=${MUT_DIR:-/mnt/ssd/i13fix-out/mut}
mkdir -p $W/drivers/power/supply
F=${SRC:-/mnt/ssd/i13fix}/drivers/power/supply/max77705-ro-battery.c
T=${SRC:-/mnt/ssd/i13fix}/tools/testing/crownlte/kick49-test.py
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
	if python3 -I $T --src $W --seqs 800 --long 30 > $W/log 2>&1; then
		echo "MUT $1: NOT caught"
	else
		caught=$((caught + 1))
		echo "MUT $1: caught ($(grep -c '^FAIL' $W/log) FAIL lines; $(grep -m1 '^FAIL' $W/log | cut -c1-90))"
	fi
}
m s1-highlimit-on-battery-ntc 'if (tu >= T49_HIGHLIMIT_BLOCK)' 'if (tb >= T49_HIGHLIMIT_BLOCK)'
m s1-no-usb-hold 'else if (tu > T49_HIGHLIMIT_RECOV && m->t49_health == T49_OVERHEATLIMIT)' 'else if (0)'
m s1-limit-recovers-at-usb 'if (tu >= T49_HIGHLIMIT_BLOCK)
		m->t49_health = T49_OVERHEATLIMIT;' 'if (tu >= T49_HIGHLIMIT_BLOCK)
		m->t49_health = T49_OVERHEATLIMIT;
	else if (m->t49_health == T49_OVERHEATLIMIT && tu <= T49_HIGHLIMIT_RECOV)
		m->t49_health = T49_GOOD;'
m s2-no-cv-rule 'if (m->t49_swell && !m->t49_block && conv_float_mv(s->cnfg04) > T49_SWELL_CV_MV)' 'if (0)'
m s2-old-4150-full-proxy 'if (chg_dtls_status(dtls) == POWER_SUPPLY_STATUS_FULL) {' 'if (max(s->vcell_mv, s->avgvcell_mv) >= T49_SWELL_CV_MV) {'
m timer-lcd-ignored '} else if (lcd && m->t49_stop_timer) {' '} else if (0) {'
m timer-no-discharge-reset 'if (s->iavg_ma < 0)
		m->t49_dcnt' 'if (0)
		m->t49_dcnt'
m timer-recharge-3h '#define T49_RECHG_EXPIRED_MS	5400000ULL' '#define T49_RECHG_EXPIRED_MS	10800000ULL'
m timer-no-current-scaling 'e = div_u64(e * T49_STANDARD_CURR, curr);' 'e = e;'
m cadence-every-poll '#define T49_FULL_POLL_S		30' '#define T49_FULL_POLL_S		10'
m full-gate-closed-stops 'if (m->t49_mode_none && m->t49_block && m->restart_en)' 'if (m->t49_mode_none && m->t49_block)'
m recharge-4200 '#define T49_RECHG_MV		4280' '#define T49_RECHG_MV		4200'
m swell-block-42 '#define T49_SWELL_HIGH_BLOCK	410' '#define T49_SWELL_HIGH_BLOCK	420'
m mix-435 '#define T49_MIX_INPUT_MA	425' '#define T49_MIX_INPUT_MA	435'
m old-charger-ntc-44 '	/* sec_bat_get_battery_info() -> sec_bat_cisd_check(), every poll */' '	if (tc >= 440) return "charger NTC hot";
	/* sec_bat_get_battery_info() -> sec_bat_cisd_check(), every poll */'
m no-notchg-reset '		/* then the swelling check sees NOT_CHARGING */
		m->t49_swell = false;' '		/* then the swelling check sees NOT_CHARGING */'
m no-detach-swell-reset '			t49_set_charge(m, T49_CHG_OFF);
			m->t49_swell = false;	/* no-charge cable: swelling NONE */
		}
		/* every DISCHARGING poll: the swelling check resets swelling */
		m->t49_swell = false;' '			t49_set_charge(m, T49_CHG_OFF);
		}'
m cool-recov-21 '#define T49_COOL_RECOV		200' '#define T49_COOL_RECOV		210'
m wpc-high-50 '#define T49_WPC_HIGH_BLOCK	450' '#define T49_WPC_HIGH_BLOCK	500'
m s4-temperature-stop-keeps-timer 't49_set_status(m, T49_ST_NOTCHG);	/* R4-S4: timer restored */' 'm->t49_status = T49_ST_NOTCHG;'
m s4-no-status-reset '	if (st == T49_ST_NOTCHG || st == T49_ST_DISCH) {
		m->t49_expired_ms = T49_EXPIRED_MS;' '	if (st == T49_ST_DISCH) {
		m->t49_expired_ms = T49_EXPIRED_MS;'
m s5-unknown-display-counts 'bool lcd = m->t49_disp != 0;' 'bool lcd = m->t49_disp > 0;'
m cisd-no-latch '	if (m->t49_status != T49_ST_NOTCHG) {
		/* VBAT_OVP' '	if (0) {
		/* VBAT_OVP'
m uv-not-sticky '(s->cnfg00 & CNFG00_CHG)) ||
	     m->t49_health == T49_UV))' '(s->cnfg00 & CNFG00_CHG)) ||
	     0))'
m missing-ignored '	if (!s->present) {
		m->t49_health = T49_MISSING;' '	if (0) {
		m->t49_health = T49_MISSING;'
m s7-detach-keeps-count '			m->t49_cisd_cnt = 0;
			m->t49_cisd_ov = false;
			t49_set_status(m, T49_ST_DISCH);
			m->t49_wpc_limit = false;
			m->t49_mix = false;
			m->t49_health = T49_GOOD;
			m->t49_vbatovlo = false;
			t49_set_charge(m, T49_CHG_OFF);' '			m->t49_cisd_ov = false;
			t49_set_status(m, T49_ST_DISCH);
			m->t49_wpc_limit = false;
			m->t49_mix = false;
			m->t49_health = T49_GOOD;
			m->t49_vbatovlo = false;
			m->t49_chg_mode = T49_CHG_OFF;
			m->t49_block = true;'
m s7-no-detach-state-reset '			m->t49_cisd_cnt = 0;
			m->t49_cisd_ov = false;' '			m->t49_cisd_cnt = 0;'
m s8-notchg-sets-no-state 'if (m->t49_cisd_cnt < T49_CISD_VBAT_CNT || m->t49_cisd_ov)' 'if (m->t49_cisd_cnt < T49_CISD_VBAT_CNT || m->t49_cisd_ov || m->t49_status == T49_ST_NOTCHG)'
m s8-notchg-stops 'if (m->t49_status != T49_ST_NOTCHG) {
		/* VBAT_OVP' 'if (1) {
		/* VBAT_OVP'
m set-charge-keeps-count '	if (m->t49_block)
		m->t49_cisd_cnt = 0;' ''
# int14 r4: G-CHG-RESTART open is the live behaviour; its restart path
m r4-full-gate-open-no-stop 'if (m->t49_mode_none && m->t49_block && m->restart_en)' 'if (0)'
m r4-recharge-closed-rule 'if (m->restart_en ? s->vcell_mv > v : dtls > 0x2)' 'if (dtls > 0x2)'
m r4-edge-ignored '	if (dtls != 0x0b && dtls != 0x08 && !m->t49_rechg_edge)' '	if (dtls != 0x0b && dtls != 0x08)'
m r4-08-ignored '	if (dtls != 0x0b && dtls != 0x08 && !m->t49_rechg_edge)' '	if (dtls != 0x0b && !m->t49_rechg_edge)'
m r4-0b-ignored '	if (dtls != 0x0b && dtls != 0x08 && !m->t49_rechg_edge)' '	if (dtls != 0x08 && !m->t49_rechg_edge)'
m r4-edge-not-consumed '	m->t49_rechg_edge = false;
	exynos9810_max77705_chg_cnfg00_lock();' '	exynos9810_max77705_chg_cnfg00_lock();'
m r4-detach-keeps-edge '		m->t49_rechg_edge = false;
		t49_event(m, 0, T49_EV_SW_MODE);' '		t49_event(m, 0, T49_EV_SW_MODE);'
m r4-gate-ignored '	if (!m->restart_en)
		return;
	/* 4.9 reads CHG_DTLS after its kick */' '	/* 4.9 reads CHG_DTLS after its kick */'
m r4-owed-never '	if (!m->restart_off && !m->chg_reinit)
		return NULL;
	m->chg_reinit = false;' '	if (1)
		return NULL;
	m->chg_reinit = false;'
m r4-failed-on-not-retried '		m->restart_off = true;	/* from here on CHG must end up set */' '		m->restart_off = false;'
m r4-awake-not-held '	bool restart_hold = m->restart_off && !m->kick_dead' '	bool restart_hold = false && m->restart_off && !m->kick_dead'
# int14 r5 (Sol R4-S1/S2)
m r5-s1-chg-on-before-policy '	if (!why)
		why = mx_chg_on_owed(m, m->chg_reinit ? "attach" : "retry");' '	{
		const char *o = mx_chg_on_owed(m, m->chg_reinit ? "attach" : "retry");

		if (!why)
			why = o;
	}'
m r5-cnfg-cleared-refused '	return cnfg00 == want ||
	       ((m->restart_off || m->chg_reinit) && (want & MX_RESTART_CHG) &&
		cnfg00 == (want & ~MX_RESTART_CHG));' '	return cnfg00 == want;'
# Sol R4-S2's repro: the r4 hold (a failed sample takes it) with the unplug
# not ending the pending restart. Each half alone is an equivalent mutant
# (either one keeps the hold released after a confirmed unplug).
m r5-s2-r4-hold-after-unplug 'm->in_state == MX_IN_PLUGGED &&
			    m->t49_health' '(m->in_state == MX_IN_PLUGGED || !s) &&
			    m->t49_health' '		if (!plugged && m->restart_off) {' '		if (0) {'
m r5-s2-input-not-remembered '		m->in_state = plugged ? MX_IN_PLUGGED : MX_IN_UNPLUGGED;
	}' '		m->in_state = plugged ? MX_IN_PLUGGED : MX_IN_UNPLUGGED;
	} else {
		m->in_state = MX_IN_UNKNOWN;
	}'
m r5-s2-hold-ignores-kick-dead '	bool restart_hold = m->restart_off && !m->kick_dead' '	bool restart_hold = m->restart_off'
m r5-hold-in-safety-cisd-stop '			    m->t49_health != T49_SAFETY && m->t49_health != T49_VBAT_OVP &&
			    m->t49_health != T49_OV' '			    m->t49_health != T49_OV'
m r5-hold-in-input-fault '			    m->t49_health != T49_OV && m->t49_health != T49_UV &&
			    !(m->t49_status' '			    !(m->t49_status'
m r5-hold-at-full '			    !(m->t49_status == T49_ST_FULL && m->t49_mode_none);' '			    true;'
m r5-unbind-ignores-policy '	if (!m->chg_on_ok) {' '	if (0) {'
m r5-unbind-ignores-kick-dead '	if (m->kick_dead) {
		dev_warn(m->dev, "G-CHG-RESTART: CHG left cleared at unbind/shutdown: permanent kick fault' '	if (0) {
		dev_warn(m->dev, "G-CHG-RESTART: CHG left cleared at unbind/shutdown: permanent kick fault'
m r6-unbind-chg-on-when-unplugged '	if (!m->chg_on_ok) {' '	if (!m->chg_on_ok && m->in_state != MX_IN_UNPLUGGED) {'
# int15 request R1: the CNFG_00 lock shared with the USB-C boost (the harness aborts without it)
m r1-restart-unlocked '	exynos9810_max77705_chg_cnfg00_lock();	/* int15: read .. CHG on read-back */
' '' '	exynos9810_max77705_chg_cnfg00_unlock();
	if (off_why || why) {' '	if (off_why || why) {'
m r1-owed-unlocked '	exynos9810_max77705_chg_cnfg00_lock();	/* int15: shared with the USB-C boost RMW */
' '' '	exynos9810_max77705_chg_cnfg00_unlock();
	if (why) {' '	if (why) {'
echo "mutants: $caught of $total caught"
rm -rf $W
