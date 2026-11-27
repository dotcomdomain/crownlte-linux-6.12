#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Host test of the crownlte sleep-1 decision model: extracts the
# e9810-sleep-pure block of include/soc/samsung/exynos9810-sleep.h, compiles
# tools/testing/crownlte/e9810-sleep-test.c against it with -Wall -Werror,
# and passes the samsung,wakeup-stat-irqno values of
# arch/arm64/boot/dts/exynos/exynos9810-crownlte-sleep1.dtsi for the check
# against the 4.9 table. Documentation/crownlte/sleep-1.md section 8.
# Usage: tools/testing/crownlte/e9810-sleep-test.sh   (from the kernel tree)
set -eu
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
h=include/soc/samsung/exynos9810-sleep.h
a=$(grep -n 'e9810-sleep-pure-begin' "$h" | cut -d: -f1)
b=$(grep -n 'e9810-sleep-pure-end' "$h" | cut -d: -f1)
[ -n "$a" ] && [ -n "$b" ] && [ "$a" -lt "$b" ]
sed -n "${a},${b}p" "$h" > "$t/pure.h"
cc -std=gnu11 -Wall -Wextra -Werror -O2 -I"$t" \
	-o "$t/t" tools/testing/crownlte/e9810-sleep-test.c
irq=$(sed -n '/samsung,wakeup-stat-irqno/,/>;/p' \
	arch/arm64/boot/dts/exynos/exynos9810-crownlte-sleep1.dtsi |
	tr -c '0-9\n' ' ' | tr -s ' ' '\n' | grep -v '^$' | tr '\n' ' ')
irq2=$(sed -n 's/.*samsung,wakeup-stat2-irqno = <\([0-9 ]*\)>;.*/\1/p' \
	arch/arm64/boot/dts/exynos/exynos9810-crownlte-sleep1.dtsi)
# shellcheck disable=SC2086
"$t/t" $irq -- $irq2

# The real undo and thaw-logging functions of the driver (in file order)
# and the arm64 PSCI CPU_ON boot, against mocks.
driver=drivers/soc/samsung/exynos9810-sleep.c
sed -n \
	-e '/^#define E9S_APRTC_BASE[[:space:]]/,/^#define E9S_APRTC_MAX_S[[:space:]]/p' \
	-e '/^#define E9S_NOTES[[:space:]]/,/^} e9s_notes;$/p' \
	-e '/^static __printf(2, 3) void e9s_note(/,/^}/p' \
	-e '/^static void e9s_notes_flush(/,/^}/p' \
	-e '/^static void e9s_win_put(/,/^}/p' \
	-e '/^static void e9s_win_rec(/,/^}/p' \
	-e '/^static bool e9s_thaw_logging(/,/^}/p' \
	-e '/^static void e9s_thaw_log_set(/,/^}/p' \
	-e '/^static u64 e9s_ticks_us(/,/^}/p' \
	-e '/^static int e9s_cpu_prepare_up(/,/^}/p' \
	-e '/^static int e9s_cpu_starting(/,/^}/p' \
	-e '/^static int e9s_cpu_online(/,/^}/p' \
	-e '/^static void e9s_thaw_begin(/,/^}/p' \
	-e '/^static void e9s_thaw_log_decide(/,/^}/p' \
	-e '/^static bool e9s_restart_route_ok(/,/^}/p' \
	-e '/^static int e9s_cpu0_disarm(/,/^}/p' \
	-e '/^static void e9s_cal_cancel(/,/^}/p' \
	-e '/^static int e9s_cal_arm(/,/^}/p' \
	-e '/^static void e9s_wake_status_clear(/,/^}/p' \
	-e '/^static int e9s_wmask4_index(/,/^}/p' \
	-e '/^static void e9s_trial_stat2_mask(/,/^}/p' \
	-e '/^static void e9s_trial_stat2_restore(/,/^}/p' \
	-e '/^static bool e9s_bcd_sec_ok(/,/^}/p' \
	-e '/^static int e9s_aprtc_off(/,/^}/p' \
	-e '/^static int e9s_aprtc_panic(/,/^}/p' \
	-e '/^static void e9s_trial_aprtc_back(/,/^}/p' \
	-e '/^static void e9s_trial_aprtc_arm(/,/^}/p' \
	-e '/^static void e9s_trial_aprtc_wake(/,/^}/p' \
	-e '/^static int e9s_prepare_late(/,/^}/p' \
	-e '/^static const char \* const e9s_wake_clear_name\[\] = {$/,/^};$/p' \
	-e '/^static __printf(2, 3) void e9s_crumb(/,/^}/p' \
	-e '/^static void e9s_deep_exit(/,/^}/p' \
	-e '/^static int e9s_enter(/,/^}/p' \
	-e '/^static void e9s_pads_restart(/,/^}/p' \
	-e '/^static const char \* const e9s_win_name\[\] = {$/,/^};$/p' \
	-e '/^static void e9s_win_report(/,/^}/p' \
	-e '/^static void e9s_wake(/,/^}/p' \
	-e '/^static void e9s_syscore_resume(/,/^}/p' "$driver" > "$t/undo-driver.h"
for f in e9s_notes_flush e9s_win_put e9s_win_rec e9s_win_report e9s_thaw_logging e9s_thaw_log_set e9s_ticks_us \
	e9s_cpu_prepare_up e9s_cpu_starting e9s_cpu_online e9s_thaw_begin \
	e9s_thaw_log_decide e9s_restart_route_ok e9s_cpu0_disarm \
	e9s_cal_cancel e9s_cal_arm e9s_wake_status_clear e9s_prepare_late \
	e9s_wmask4_index e9s_trial_stat2_mask e9s_trial_stat2_restore \
	e9s_bcd_sec_ok e9s_aprtc_off e9s_aprtc_panic e9s_trial_aprtc_back \
	e9s_trial_aprtc_arm e9s_trial_aprtc_wake \
	e9s_deep_exit e9s_enter e9s_pads_restart e9s_wake e9s_syscore_resume; do
	grep -q "^static [a-z0-9 ]* $f(" "$t/undo-driver.h"
done
grep -q '^#define E9S_APRTC_MAX_S[[:space:]]' "$t/undo-driver.h"
# deepret-a TRIAL ONLY (sleep-1.md 26.8): the AP RTC is the K49 block, mapped
# only in e9s_trial_start() after its no-plan return (a daily DT never maps
# it), read and written only through aprtc_rd()/aprtc_wr(), written only at
# INTP, RTCALM and ALMSEC; armed only on a running plan's deep step, after
# the 0x644 retry mask and before the wake status clear; never in .enter;
# taken back in syscore resume after the CAL exit (which restores CMU_APM)
# and before the mask rewrite, and at .wake after the 0x644 restore and
# before a pads restart
grep -q '^#define E9S_APRTC_BASE[[:space:]]*0x141e0000$' "$driver"
[ "$(grep -c 'E9S_APRTC_BASE, E9S_APRTC_SIZE' "$driver")" = 1 ]
[ "$(grep -c 'e9s\.aprtc = ' "$driver")" = 1 ]
[ "$(grep -c 'e9s\.aprtc +' "$driver")" = 2 ]
sed -n '/^static void e9s_trial_aprtc_map(/,/^}/p' "$driver" |
	grep -q '^	e9s.aprtc = devm_ioremap(dev, E9S_APRTC_BASE, E9S_APRTC_SIZE);$'
[ "$(grep -c 'e9s_trial_aprtc_map(dev);' "$driver")" = 1 ]
sed -n '/^static void e9s_trial_start(/,/^}/p' "$driver" |
	awk '/if \(!e9s.plan_n\)/{p=NR} /^		return;$/{if (p && !r) r=NR}
		/register_pm_notifier\(&e9s_plan_nb\);/{n=NR}
		/e9s_trial_aprtc_map\(dev\);/{m=NR}
		/e9s_plan.active = true;/{a=NR}
		END{exit !(p && r == p + 1 && n > r && m > n && a == m + 1)}'
grep 'aprtc_wr(' "$driver" | grep -v '^static void aprtc_wr(' > "$t/aprtc-wr.txt"
[ "$(wc -l < "$t/aprtc-wr.txt")" -ge 5 ]
if grep -vE 'aprtc_wr\(APRTC_(INTP|RTCALM|ALMSEC), ' "$t/aprtc-wr.txt"; then
	echo "e9810-sleep-test: an AP RTC write outside INTP, RTCALM and ALMSEC" >&2
	exit 1
fi
sed -n '/^static bool e9s_plan_deep_step(/,/^}/p' "$driver" > "$t/step.c"
grep -q '^	return e9s_plan_running() && e9s_plan.armed &&$' "$t/step.c"
grep -q '^	       e9s.plan_mode\[e9s_plan.step\] == E9810_PLAN_DEEP;$' "$t/step.c"
[ "$(grep -c 'e9s_trial_aprtc_arm(c);' "$driver")" = 1 ]
sed -n '/^static int e9s_prepare_late(/,/^}/p' "$driver" |
	awk '/if \(!c->deep\)/{d=NR} /e9s_trial_stat2_mask\(c\);/{m=NR}
		/if \(e9s_plan_deep_step\(\)\)/{s=NR} /e9s_trial_aprtc_arm\(c\);/{a=NR}
		/^	e9s_wake_status_clear\(c\);$/{c=NR}
		END{exit !(d && m && s && a && c && d < m && m < s && a == s + 1 && a < c)}'
if sed -n -e '/^static int e9s_enter(/,/^}/p' "$driver" |
	grep -nE 'aprtc_(rd|wr)\(|e9s_aprtc_off|e9s_trial_aprtc|e9s\.aprtc[^_]'; then
	echo "e9810-sleep-test: .enter touches the AP RTC" >&2
	exit 1
fi
# fix3 (sleep-1.md 26.10, Sol R2-2/R2-3): the CAL exit helper reads the AP
# RTC once, CURTICCNT for the dat crumb, only with the alarm armed and the
# APB flag clear, after the flag clear and the DAT retry; the cal crumb
# carries the retry count and the dat crumb is the helper's last line
# fix4 (sleep-1.md 26.11, Sol R3-1/R3-3): `dat` (aprtc=read or skip) before
# that read, then the read in the tick crumb with TICCKSEL, the last lines
if sed -n '/^static void e9s_deep_exit(/,/^}/p' "$driver" |
	grep -nE 'aprtc_(rd|wr)\(|e9s_aprtc_off|e9s_trial_aprtc|e9s\.aprtc[^_]' |
	grep -vE '^[0-9]+:			  aprtc_rd\(APRTC_CURTICCNT\) - c->aprtc_tick0,$'; then
	echo "e9810-sleep-test: the CAL exit touches the AP RTC" >&2
	exit 1
fi
sed -n '/^static void e9s_deep_exit(/,/^}/p' "$driver" |
	awk '/e9s_crumb\("cal", "%s=%d retry=%u\\n", c->early \? "earlywakeup" : "exit",$/{c=NR}
		c && NR == c + 1 && /^		  ret, pads_ok \? c->pad_rest.dat_mismatch : 0\);$/{cr=1}
		/WRITE_ONCE\(e9s.aprtc_apb_off, false\);/{f=NR}
		/samsung_pinctrl_sys_sleep_dat_retry\(&c->pad_late\);/{d=NR}
		/^		left = c->pad_late.dat_mismatch;$/{l=NR}
		/^	tick = c->aprtc_armed && !READ_ONCE\(e9s.aprtc_apb_off\);$/{g=NR}
		/^	e9s_crumb\("dat", "left=%u aprtc=%s\\n", left, tick \? "read" : "skip"\);$/{a=NR}
		/^	if \(tick\)$/{i=NR}
		/^		e9s_crumb\("tick", "aprtc=\+%x ticcksel=%u\\n",$/{t=NR}
		/aprtc_rd\(APRTC_CURTICCNT\)/{r=NR; n++}
		/^			  APRTC_RTCCON_TICCKSEL\(c->aprtc_con\)\);$/{s=NR}
		/e9s_crumb\(/{k++}
		/^}/{z=NR}
		END{exit !(c && cr && f > c && d > f && l == d + 1 && g > l && a == g + 1 &&
			   i == a + 1 && t == i + 1 && r == t + 1 && n == 1 && s == r + 1 &&
			   z == s + 1 && k == 4)}'
# fix2 (sleep-1.md 26.9, Sol R1-3): the AP RTC's APB clock is "not known
# on" from right before the call (before the smc crumb) until a CAL exit or
# earlywakeup returns 0 (or no call was made); the take-back, the panic
# notifier and the arming check it before any access
[ "$(grep -c 'WRITE_ONCE(e9s.aprtc_apb_off, ' "$driver")" = 3 ]
sed -n '/^static int e9s_enter(/,/^}/p' "$driver" |
	awk '/WRITE_ONCE\(e9s.aprtc_apb_off, true\);/{t=NR; n++}
		/e9s_crumb\("smc",/{s=NR} /ret = cpu_suspend\(0, e9s_finisher\);/{c=NR}
		/if \(!c->smc\) \{/{m=NR}
		/WRITE_ONCE\(e9s.aprtc_apb_off, false\);/{f=NR}
		/e9s_cal_cancel\(phy, "no firmware call"\);/{x=NR}
		END{exit !(t && s && c && m && f && x && n == 1 && s == t + 2 && c > s && m > c && f == m + 1 && x == f + 1)}'
sed -n '/^static void e9s_deep_exit(/,/^}/p' "$driver" |
	awk '/c->cal_ret = ret;/{r=NR} /if \(ret\)/{i=NR}
		/e9s_fault\(E9810_FAULT_CAL_EXIT\);/{e=NR} /^	else$/{if (e && !l) l=NR}
		/WRITE_ONCE\(e9s.aprtc_apb_off, false\);/{f=NR}
		END{exit !(r && i && e && l && f && i > r && e == i + 1 && l == e + 1 && f == l + 1)}'
sed -n '/^static void e9s_trial_aprtc_back(/,/^}/p' "$driver" |
	awk '/if \(!c->aprtc_armed\)/{a=NR} /if \(READ_ONCE\(e9s.aprtc_apb_off\)\) \{/{g=NR}
		/c->aprtc_off = -EAGAIN;/{e=NR} /aprtc_rd\(/{if (!r) r=NR}
		END{exit !(a && g && e && r && a < g && g < e && e < r)}'
sed -n '/^static int e9s_aprtc_panic(/,/^}/p' "$driver" |
	grep -q '^	if (READ_ONCE(e9s.aprtc_owned) && !READ_ONCE(e9s.aprtc_apb_off))$'
sed -n '/^static void e9s_trial_aprtc_arm(/,/^}/p' "$driver" |
	awk '/else if \(READ_ONCE\(e9s.aprtc_apb_off\)\)/{g=NR} /aprtc_rd\(/{if (!r) r=NR}
		END{exit !(g && r && g < r)}'
# fix3 (sleep-1.md 26.10, Sol R2-1): owned, then the comparator off and INTP
# cleared and read back (e9s_aprtc_off()), not armed if that fails; only then
# owned again, ALMSEC and RTCALM 0x41; no other INTP or RTCALM write
sed -n '/^static void e9s_trial_aprtc_arm(/,/^}/p' "$driver" |
	awk '/WRITE_ONCE\(e9s.aprtc_owned, true\);/{if (!o1) o1=NR; else o2=NR; n++}
		/^	if \(e9s_aprtc_off\(\)\) \{$/{x=NR}
		/^		return;$/{if (x && !rt) rt=NR}
		/^	\}$/{if (x && !cb) cb=NR}
		/aprtc_wr\(APRTC_ALMSEC, want\);/{s=NR}
		/aprtc_wr\(APRTC_RTCALM, APRTC_RTCALM_ARM\);/{a=NR}
		/aprtc_wr\(APRTC_INTP|aprtc_wr\(APRTC_RTCALM, 0/{bad=NR}
		/aprtc_(rd|wr)\(/{if (o1 && !x) bad=NR}
		END{exit !(n == 2 && x > o1 && rt > x && cb == rt + 1 && o2 == cb + 1 &&
			   s > o2 && a == s + 1 && !bad)}'
sed -n '/^static void e9s_syscore_resume(/,/^}/p' "$driver" |
	awk '/if \(!c->smc\) \{/{s=NR} /e9s_crumb\("sys",/{y=NR}
		/if \(c->aprtc_armed\) \{/{g=NR}
		/e9s_trial_aprtc_back\(c, true\);/{b=NR; n++}
		/e9s_crumb\("rtc",/{k=NR}
		/e9s_write_sleep_masks\(0, 0\);/{m=NR}
		END{exit !(s && y && g && b && k && m && n == 1 && s < y && y < g && b == g + 1 && k == b + 1 && k < m)}'
# fix2 (26.9): the CAL exit, the pad restore and the wake status read are
# out of syscore resume (they run in .enter, before every syscore resume)
if sed -n '/^static void e9s_syscore_resume(/,/^}/p' "$driver" |
	grep -nE 'cal_pm_exit|cal_pm_earlywakeup|samsung_pinctrl_sys_sleep_|PMU_WAKEUP_STAT|ALIVE_EINT_PEND|deep_return'; then
	echo "e9810-sleep-test: syscore resume still runs the CAL exit, the pads or CL0" >&2
	exit 1
fi
[ "$(grep -c 'cal_pm_exit(e9s.sleep_mode)' "$driver")" = 1 ]
[ "$(grep -c 'samsung_pinctrl_sys_sleep_restore(&c->pad_rest)' "$driver")" = 1 ]
[ "$(grep -c 'e9s_deep_exit(c);' "$driver")" = 1 ]
[ "$(grep -c 'e9s_trial_aprtc_back(c, ' "$driver")" = 2 ]
sed -n '/^static void e9s_wake(/,/^}/p' "$driver" |
	awk '/e9s_trial_stat2_restore\(c\);/{t=NR} /e9s_trial_aprtc_wake\(c\);/{a=NR}
		/if \(c->pads_restart\)/{p=NR} END{exit !(t && a && p && a == t + 1 && p == a + 1)}'
# the take-back precedes the 0x610 restore, which follows the report
sed -n '/^static void e9s_trial_aprtc_wake(/,/^}/p' "$driver" |
	awk '/e9s_trial_aprtc_back\(c, false\);/{b=NR} /if \(c->aprtc_back\) \{/{r=NR}
		/ret = pmu_wr\(e9s.wmask_off\[0\], c->trial_m610_was\);/{w=NR}
		END{exit !(b && r && w && b < r && r < w)}'
# the panic notifier is registered only next to the mapping
[ "$(grep -c 'atomic_notifier_chain_register(&panic_notifier_list,' "$driver")" = 1 ]
sed -n '/^static void e9s_trial_aprtc_map(/,/^}/p' "$driver" |
	grep -q '^	atomic_notifier_chain_register(&panic_notifier_list, &e9s_aprtc_panic_nb);$'
grep -q '^static __printf(2, 3) void e9s_crumb(' "$t/undo-driver.h"
# deepret-a (sleep-1.md 26): the crumbs are TRIAL ONLY (plan running, first
# check), go to pstore without printk and leave the write buffer; in .enter
# the smc crumb is the last thing before the CNTPCT read and the call; fix2
# (26.9, Sol R1-2): the ret crumb is the first thing after the read that
# follows the call and reads no register, the back crumb's PMU reads only
# under the plan gate; then the no-SMC branch, the CAL exit and only then
# the CL0 re-arm (Sol R1-1)
sed -n '/^static __printf(2, 3) void e9s_crumb(/,/^}/p' "$driver" |
	awk '/if \(!e9s_plan_running\(\)\)/{g=NR} /return;/{if (!r) r=NR}
		/pstore_console_crumb\(buf, n\);/{w=NR} /mb\(\);/{m=NR}
		/^}/{e=NR} END{exit !(g && r == g + 1 && w && m == w + 1 && e == m + 1)}'
[ "$(grep -c 'pstore_console_crumb(buf, n);' "$driver")" = 1 ]
[ "$(grep -c '[^_]pstore_console_crumb(' "$driver")" = 2 ]
sed -n '/^static int e9s_enter(/,/^}/p' "$driver" |
	awk '/e9s_crumb\("smc",/{s=NR} /c->cnt0 = __arch_counter_get_cntpct\(\);/{a=NR}
		/ret = cpu_suspend\(0, e9s_finisher\);/{c=NR}
		/c->cnt1 = __arch_counter_get_cntpct\(\);/{b=NR}
		/e9s_crumb\("ret",/{t=NR}
		/^	if \(e9s_plan_running\(\)\)$/{g=NR}
		/e9s_crumb\("back",/{k=NR}
		/if \(!c->smc\) \{/{n=NR}
		/^	e9s_deep_exit\(c\);$/{x=NR}
		/c->wdt_back = s3c2410wdt_crownlte_deep_return\(&c->wdt_found,$/{w=NR}
		/e9s_crumb\("wdt",/{z=NR}
		/pmu_rd\(|readl\(/{if (c && !g && NR > c) bad=NR}
		/return 0;/{e=NR}
		END{exit !(s && a == s + 3 && c == a + 1 && b == c + 1 && t > b && g == t + 2 &&
			   k == g + 1 && n > k && x > n && w > x && z > w && e > z && !bad)}'
# the ret crumb: the cycle and CNTPCT only (two lines, no register read)
sed -n '/^static int e9s_enter(/,/^}/p' "$driver" |
	awk '/e9s_crumb\("ret", "ret=%d psci=%d smc=%d dt=%llx\\n",$/{t=NR}
		t && NR == t + 1 && /^		  ret, c->psci_ret, c->smc, c->cnt1 - c->cnt0\);$/{ok=1}
		END{exit !(t && ok)}'
# the re-arm writes the PMU routing before the count and WTCON (unmasking
# never delays a reset), all under wdt->lock, then re-checks the recovery;
# fix2 (Sol R1-4): "kept" only after a proof (routing, WTCON, WTCNT twice),
# and a re-arm is proven again
sed -n '/^int s3c2410wdt_crownlte_deep_return(/,/^}/p' drivers/watchdog/s3c2410_wdt.c |
	awk '/spin_lock_irqsave\(&wdt->lock, flags\);/{l=NR}
		/s3c2410wdt_crownlte_prove\(wdt, p\);/{if (!p1) p1=NR; else p2=NR}
		/wtdat == wdt->count && !crownlte_wdt_proof_faults\(p\)\) \{/{k=NR}
		/s3c2410wdt_route_direct\(wdt\);/{r=NR}
		/writel\(wdt->count, wdt->reg_base \+ S3C2410_WTDAT\);/{d=NR}
		/writel\(wdt->count, wdt->reg_base \+ S3C2410_WTCNT\);/{c=NR}
		/writel\(wdt->wtcon_armed, wdt->reg_base \+ S3C2410_WTCON\);/{o=NR}
		/s3c2410wdt_rescue_recheck\(wdt\)/{q=NR}
		/if \(crownlte_wdt_proof_faults\(p\)\)/{f=NR}
		/spin_unlock_irqrestore\(&wdt->lock, flags\);/{u=NR}
		END{exit !(l && p1 && k && r && d && c && o && q && p2 && f && u && l < p1 && p1 < k &&
			   k < r && r < d && d < c && c < o && o < q && q < p2 && f == p2 + 1 && f < u)}'
# fix2 (sleep-1.md 20.6): .prepare checks the restart route before any
# other late check; .wake restarts last, after the thaw report
grep -q '^	if (!e9s_restart_route_ok())$' "$driver"
sed -n '/^static int e9s_prepare(/,/^}/p' "$driver" |
	awk '/e9s_thaw_begin\(\);/{t=NR} /if \(!e9s_restart_route_ok\(\)\)/{r=NR}
		/exynos9810_max77705_otg_host\(\)/{o=NR} END{exit !(t && r && o && t < r && r < o)}'
sed -n '/^static void e9s_wake(/,/^}/p' "$driver" |
	awk '/e9s_thaw_log_set\(false\);/{l=NR} /e9s_pads_restart\(c\);/{p=NR}
		/^}/{e=NR} END{exit !(l && p && e && l < p && p == e - 1)}'
# the CAL exit is not made conditional on the pad restore (20.6); fix2
# (26.9): the wake status is read first, then the pads, then the CAL
sed -n '/^static void e9s_deep_exit(/,/^}/p' "$driver" |
	awk '/c->wakeup_stat = pmu_rd\(PMU_WAKEUP_STAT\);/{w=NR}
		/ALIVE_EINT_PEND\(b\)/{p=NR}
		/samsung_pinctrl_sys_sleep_restore\(/{r=NR} /cal_pm_exit\(e9s.sleep_mode\);/{x=NR}
		/if \(!pads_ok\) \{/{f=NR} END{exit !(w && p && r && x && f && w < p && p < r && r < f && f < x)}'
# fix4 (20.8): the outputs' DAT retry right after the CAL call, the last
# thing of the CAL exit (before the CL0 re-arm, the masks, the CPU0 disarm
# and the thaw decision: no device resumed yet)
sed -n '/^static void e9s_deep_exit(/,/^}/p' "$driver" |
	awk '/cal_pm_exit\(e9s.sleep_mode\);/{x=NR} /c->cal_ret = ret;/{c=NR}
		/if \(pads_ok && c->pad_rest.dat_mismatch\) \{/{g=NR}
		/samsung_pinctrl_sys_sleep_dat_retry\(&c->pad_late\);/{d=NR; n++}
		/^}/{e=NR}
		END{exit !(x && c && g && d && e && n == 1 && x < c && c < g && g == d - 1 && d < e)}'
sed -n '/^static void e9s_syscore_resume(/,/^}/p' "$driver" |
	awk '/e9s_write_sleep_masks\(0, 0\);/{m=NR} /e9s_thaw_log_decide\(!c->cal_ret && !ret2\);/{t=NR}
		END{exit !(m && t && m < t)}'
if sed -n '/^static void e9s_deep_exit(/,/^}/p' "$driver" |
	grep -nE 'pmu_wr\(|regmap_write\(|e9s_wake_status_clear|[^_]readl_poll'; then
	echo "e9810-sleep-test: the CAL exit helper writes the PMU or the wake status" >&2
	exit 1
fi
grep -q '^static __printf(2, 3) void e9s_note(' "$t/undo-driver.h"
grep -q '^static const char \* const e9s_win_name\[\] = {$' "$t/undo-driver.h"
# wakewin-a (sleep-1.md 25): the window points the undo test does not run.
# A point after each wake mask write and after the IDLE_IP masks; a CPU
# point only once the CPU reads powered off; syscore first thing for deep;
# the window closed at syscore resume before its mask rewrite, and at .wake
# by the report, which comes after the thaw report and before a restart.
sed -n '/^static void e9s_write_sleep_masks(/,/^}/p' "$driver" |
	awk '/regmap_write\(e9s.pmu, e9s.wmask_off\[i\], v\);/{w=NR}
		/e9s_win_rec\(E9810_WIN_MASK, e9s.wmask_off\[i\]\);/{m=NR}
		/PMU_IDLE_IP_MASK\(i\), E9S_IDLE_IP_MASK_SLEEP\);/{d=NR}
		/e9s_win_rec\(E9810_WIN_IDLE, 0\);/{e=NR}
		END{exit !(w && m && d && e && m == w + 1 && w < d && d < e)}'
# sleep-1.md 26.8 TRIAL ONLY (the undo test mocks this function): the
# 0x610 bits a trial clears come off the first mask (0x610) only, before
# its write; 0x644's OR stays as it was
sed -n '/^static void e9s_write_sleep_masks(/,/^}/p' "$driver" |
	awk '/^static void e9s_write_sleep_masks\(u32 m644_or, u32 m610_clr\)$/{h=NR}
		/^			v \|= m644_or;/{o=NR}
		/^		if \(!i\)/{i=NR} /^			v &= ~m610_clr;/{c=NR}
		/regmap_write\(e9s.pmu, e9s.wmask_off\[i\], v\);/{w=NR}
		END{exit !(h && o && i && c && w && o < i && c == i + 1 && w == c + 1)}'
grep -q '^	if (e9s.wmask_off\[0\] != 0x610)$' "$driver"
sed -n '/^static int e9s_cpu_dead(/,/^}/p' "$driver" |
	awk '/if \(!\(st & PMU_CPU_STATUS_ON\)\) \{/{o=NR}
		/e9s_win_rec\(E9810_WIN_CPU, cpu\);/{r=NR; n++}
		/return 0;/{if (!z) z=NR}
		END{exit !(o && r && z && n == 1 && r == o + 1 && z == r + 1)}'
sed -n '/^static int e9s_syscore_suspend(/,/^}/p' "$driver" |
	awk '/return 0;	\/\* defensive/{d=NR} /e9s_win_rec\(E9810_WIN_SYSCORE, 0\);/{r=NR}
		END{exit !(d && r && r == d + 1)}'
sed -n '/^static void e9s_syscore_resume(/,/^}/p' "$driver" |
	awk '/WRITE_ONCE\(c->win_on, false\);/{o=NR} /if \(!c->syscore_ready\)/{r=NR}
		/e9s_write_sleep_masks\(0, 0\);/{m=NR} END{exit !(o && r && m && o < r && r < m)}'
sed -n '/^static void e9s_wake(/,/^}/p' "$driver" |
	awk '/e9s_thaw_log_set\(false\);/{l=NR} /e9s_win_report\(c\);/{w=NR}
		/if \(c->pads_restart\)/{p=NR} END{exit !(l && w && p && w == l + 1 && w < p)}'
[ "$(grep -c 'WRITE_ONCE(c->win_on, true);' "$driver")" = 1 ]
sed -n '/^static int e9s_prepare_late(/,/^}/p' "$driver" |
	awk '/^	e9s_wake_status_clear\(c\);$/{c=NR} /WRITE_ONCE\(c->win_on, true\);/{o=NR}
		/e9s_win_put\(E9810_WIN_CLEAR, 0, c->ws_back\[0\], c->ws_back\[1\]\);/{p=NR}
		END{exit !(c && o && p && c < o && o < p)}'
grep -q '^static const char \* const e9s_wake_clear_name\[\] = {$' "$t/undo-driver.h"
# wakewin-a TRIAL ONLY (sleep-1.md 25): the SPI 422 mask only on a plan's
# deep retry, before the clear; the CAL arming writes it with the masks,
# syscore resume writes the DT values (0), .wake restores after its report
grep -q '^#define PMU_WAKEUP_MASK4[[:space:]]*0x0644[[:space:]]' "$driver"
grep -q '^#define E9S_BT_UART_SPI[[:space:]]*422$' "$driver"
sed -n '/^static bool e9s_plan_deep_retry(/,/^}/p' "$driver" > "$t/retry.c"
grep -q '^	return e9s_plan_running() &&$' "$t/retry.c"
grep -q '^	       e9s.plan_mode\[e9s_plan.step\] == E9810_PLAN_DEEP &&$' "$t/retry.c"
grep -q '^	       e9s_plan.attempt == 1;$' "$t/retry.c"
[ "$(grep -c 'e9s_trial_stat2_mask(c);' "$driver")" = 1 ]
sed -n '/^static int e9s_prepare_late(/,/^}/p' "$driver" |
	awk '/if \(!c->deep\)/{d=NR} /if \(e9s_plan_deep_retry\(\)\)/{r=NR}
		/e9s_trial_stat2_mask\(c\);/{m=NR} /^	e9s_wake_status_clear\(c\);$/{c=NR}
		END{exit !(d && r && m && c && d < r && m == r + 1 && m < c)}'
grep -q '^	e9s_write_sleep_masks(c->trial_m644, c->trial_m610);$' "$driver"
[ "$(grep -c '^	e9s_write_sleep_masks(' "$driver")" = 2 ]
sed -n '/^static void e9s_wake(/,/^}/p' "$driver" |
	awk '/e9s_win_report\(c\);/{w=NR} /e9s_trial_stat2_restore\(c\);/{t=NR}
		/if \(c->pads_restart\)/{p=NR} END{exit !(w && t && p && t == w + 1 && t < p)}'
# wakeclr-a fix2 (sleep-1.md 24.8): the clear runs only at .prepare_late
# (interrupts on, before the final wakeup checks), deep only, before its
# line; .enter only reads the status, after its last wakeup check and
# before the log limit decision, and does not wait
grep -q '^	.prepare_late	= e9s_prepare_late,$' "$driver"
[ "$(grep -c 'e9s_wake_status_clear(c);' "$driver")" = 1 ]
sed -n '/^static int e9s_prepare_late(/,/^}/p' "$driver" |
	awk '/if \(!c->deep\)/{d=NR} /^	e9s_wake_status_clear\(c\);$/{c=NR}
		/crownlte_loglimit\(&e9s_wclr_ll\)/{l=NR}
		END{exit !(d && c && l && d < c && c < l)}'
sed -n '/^static int e9s_enter(/,/^}/p' "$driver" > "$t/enter.c"
if grep -nE 'pmu_wr\(|regmap_write\(|e9s_wake_status_clear|[umn]delay\(' "$t/enter.c"; then
	echo "e9810-sleep-test: .enter writes the wake status or waits" >&2
	exit 1
fi
awk '/e9s_cal_cancel\(phy, "wakeup pending"\);/{w=NR}
	/c->ws_late\[0\] = pmu_rd\(PMU_WAKEUP_STAT\);/{a=NR}
	/c->ws_late\[1\] = pmu_rd\(PMU_WAKEUP_STAT2\);/{b=NR}
	/c->ll = crownlte_loglimit\(&e9s_ll\);/{l=NR}
	/ret = cpu_suspend\(0, e9s_finisher\);/{s=NR}
	END{exit !(w && a && b && l && s && w < a && a < b && b < l && l < s)}' "$t/enter.c"
# wake31-a fix3 (sleep-1.md 23.8): the real wakeup report, under another
# name (the cycle scenarios keep their mock)
sed -n '/^static void e9s_report_wakeup(/,/^}/p' "$driver" |
	sed 's/^static void e9s_report_wakeup(/static void real_report_wakeup(/' \
	> "$t/report-wakeup.h"
grep -q '^static void real_report_wakeup(' "$t/report-wakeup.h"
grep -q '^} e9s_notes;$' "$t/undo-driver.h"
# .end classifies with the model, a missing CPU included (Sol R1-3)
grep -q 'out = e9810_cycle_outcome(c->deep, c->refusal, c->slept, c->smc,$' "$driver"
grep -q '^				  c->cpus_missing);$' "$driver"
# no printk in the interrupts-off functions (Sol R1-5): notes only
irqoff="e9s_win_put e9s_win_rec e9s_cpu0_disarm e9s_cal_cancel e9s_cal_arm e9s_deep_exit e9s_enter \
	aprtc_rd aprtc_wr e9s_bcd_sec_ok e9s_aprtc_off e9s_trial_aprtc_back \
	e9s_syscore_suspend e9s_wdt_routing_fix e9s_report_wakeup e9s_syscore_resume"
for f in $irqoff; do
	sed -n "/^static [a-z0-9 ]* $f(/,/^}/p" "$driver"
done > "$t/irqoff.c"
for f in $irqoff; do
	grep -q "^static [a-z0-9 ]* $f(" "$t/irqoff.c"
done
sed -n '/^static __printf(2, 3) void e9s_crumb(/,/^}/p' "$driver" >> "$t/irqoff.c"
grep -q 'void e9s_crumb(' "$t/irqoff.c"
if grep -nE '(^|[^a-z0-9_])(pr_[a-z]+|printk[a-z_]*|dev_[a-z]+|pm_pr_dbg)\(' "$t/irqoff.c"; then
	echo "e9810-sleep-test: printk in an interrupts-off function" >&2
	exit 1
fi
sed -n \
	-e '/^bool psci_cpu_boot_log;/p' \
	-e '/^static int cpu_psci_cpu_boot(/,/^}/p' \
	arch/arm64/kernel/psci.c > "$t/psci-boot.h"
grep -q '^static int cpu_psci_cpu_boot(' "$t/psci-boot.h"
cc -std=gnu11 -Wall -Wextra -Werror -Wno-unused-parameter -O2 -I"$t" \
	-o "$t/undo" tools/testing/crownlte/e9810-sleep-undo-test.c
"$t/undo"
