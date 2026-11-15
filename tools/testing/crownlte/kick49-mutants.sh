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
	python3 - "$F" "$W/drivers/power/supply/max77705-ro-battery.c" "$2" "$3" <<'EOF'
import sys
src, dst, old, new = sys.argv[1:5]
s = open(src).read()
if s.count(old) != 1:
    sys.exit("mutation anchor count %d: %s" % (s.count(old), old))
open(dst, "w").write(s.replace(old, new))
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
echo "mutants: $caught of $total caught"
rm -rf $W
