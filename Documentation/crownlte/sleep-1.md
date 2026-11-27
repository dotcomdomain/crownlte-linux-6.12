# crownlte 6.12: sleep-1, a daily system sleep path (deep = SoC SYS_SLEEP, else s2idle)

Branch `crownlte-sleep-1` on `crownlte-integration-10` 4bce5d125 (gekko `/mnt/ssd/sleep/src`).
**BUILD-ONLY: nothing on this branch has run on the phone.** Sol R1: CHANGES, all seven fixed in r1
(section 15); Sol R2: two left, fixed in r2 (section 16); r2 not reviewed yet. **T1-T3 need the
separate GPU system-sleep fix (`crownlte-gpu-pm-1`) first: the bound Mali driver vetoes every
system suspend (G12).**

Everything is a DT opt-in. With the integration-10 DTBs nothing changes: no sleep node, no
gpio-keys, no DPU/UFS/TMU/watchdog/PMIC opt-in, so the kernel behaves as int10 (s2idle only). The
trial DTBs are `exynos9810-crownlte-romram-v23a-sleep1` (deep path, PMIC RTC off) and
`...-sleep1-rtc` (adds the PMIC RTC wake alarm: **OWNER GATE S-RTC**, section 7).

Short version of what blocks real sleep today (section 4): int10 has no platform suspend ops at
all, no wake source that works in SYS_SLEEP (no power key input device, no PMIC interrupt), no
display off path, a UFS read-only guard that rejects the suspend SSU, and no gate for the USB
gadget. sleep-1 adds all of them except a real display off/on path (design 6.3.1, next stage).
**Without it a daily DT never sleeps deep while the display is on** (r1: the sleep driver reads the
display hardware and vetoes; Sol R1-S2/S3). The trial DTBs carry a display retention trial that
stops DECON-F, checks 41 registers after the sleep and restarts it, to learn whether BLK_DPU keeps
its state in SYS_SLEEP (4.9 never slept with it powered); if not, the display is dead until reboot
in that boot and deep sleep stays off (section 6.3).

## 1. Stages and owner gates

| Stage | What | Gate |
|---|---|---|
| pre | **GPU system-sleep handling (branch `crownlte-gpu-pm-1`, in progress) merged**: until then the bound Mali driver refuses every system suspend (G12), so T1-T3 cannot reach their sleep paths with the int10 DT (Mali bound) | GPU branch review |
| T1 | s2idle with the new power key as a wake source (sleep1 DTB, default mem_sleep) | none beyond the usual trial procedure |
| T2 | one deep sleep, power key wake, USB cable unplugged (sleep1 DTB, `echo deep > /sys/power/mem_sleep`) | owner present, as S1c O1 (a failed wake = dark phone until Power + Vol Down) |
| T3 | deep sleep woken by the PMIC RTC alarm (sleep1-rtc DTB) | **OWNER GATE S-RTC** (section 7) + owner present |
| D | daily DTB with the opt-ins | after T1-T3 pass, owner decision |

## 2. How 4.9 enters and leaves SYS_SLEEP (K49 = gekko `/root/crownlte-hid-kernel`)

### 2.1 Before the kernel suspends
- Android autosleep with wakelocks. While the USB gadget runs, `drivers/usb/dwc3/otg.c` holds the
  `dwc3-otg` wakelock (taken :369, released :414, created :831): **4.9 never suspends with a USB
  host attached**. With a dedicated charger (no gadget) it sleeps normally.
- The screen is always off before a system sleep: `decon_disable()` -> `decon_reg_stop*()`
  (`dpu_9810/decon_core.c:478-480`), DSIM off, panel off; screen on runs `decon_enable()` (:669).

### 2.2 Device suspend (relevant drivers)
- UFS: `ufshcd_suspend(SYSTEM_PM)` with `spm_lvl` = UFS_PM_LVL_5 (device POWERDOWN, link OFF;
  `drivers/scsi/ufs/ufshcd-pltfrm.c:241,261`, crownlte DT has no `pm_lvl_states`), then the vendor
  suspend isolates the PHY (PMU 0x724 bit 0 = 0). BLK_FSYS0 is then idle; the APM SLEEP sequence
  powers FSYS0 off with a wait (`flexpmu_cal_system_exynos9810.h`, suspend-s1.md 3.10).
- USB: dwc3 suspend, PHY off (only reached without a host, see 2.1).
- TMU: `exynos_tmu_suspend()` sends `TMU_IPC_AP_SUSPEND` (exynos_tmu.c:1670-1720), resume sends
  `AP_RESUME`.
- PMIC (`drivers/mfd/s2mps18_core.c:545-580`): `suspend_late` = `enable_irq_wake(gpa0-1 IRQ)` +
  `disable_irq`, `resume_early` the reverse.
- pinctrl (`drivers/pinctrl/samsung/pinctrl-exynos.c:727-741`): every wakeup EINT bank to the
  **analog** filter (FLTCON EN only, 0x80 per pin) for the sleep, digital (0xc0) again at resume
  (:780-805).
- gpio-keys: `enable_irq_wake()` of the power key (gpa2-4) and Bixby (gpa0-6) EINTs.

### 2.3 CPUs, then syscore (interrupts off, CPU0 alone)
- Non-boot CPUs go down through `exynos_hotplug_out_callback()` (`exynos-powermode.c:708`):
  `cal_cpu_disable()`, `cal_cluster_disable()` for the last core of a cluster; CPU_DEAD polls the
  core power status and BUG()s after 2 s.
- `exynos_pm_syscore_suspend()` (`exynos-pm.c:291`): refuses when the CP was reset ("sleep canceled
  by CP reset"), chooses SYS_SLEEP (mode 8; USBL2 mode 12 only for OTG host), then
  `exynos_prepare_sys_powerdown()` (`exynos-powermode.c:646`): IDLE_IP masks (all ones),
  `exynos_set_wakeupmask()` (:633): **PMU 0x60c = the EINT wake mask** (bit 2 * eint_offset + pin
  per wake-enabled EINT, `pinctrl-exynos.c:448-466`) and the SYS_SLEEP column of `wakeup-masks`
  (0x610 0xd00f7e7e, 0x614/0x618 0xffff00ff, 0x644 0; DT49 :4916-4934), then `cal_pm_enter(8)`,
  whose enter sequence hands CPU0's next WFI to the APM (INTR_GEN GRP2 enable, INFORM0 =
  `CPU_INFORM_SLEEP` = 0x4: the CAL writes the firmware hint, not the mode number 8).
- The CL0 watchdog stays armed: `s3c2410wdt_syscore_suspend()` only pets (`s3c2410_wdt.c:1036`).

### 2.4 The firmware call
`exynos_pm_enter()` (`exynos-pm.c:341`): `arm_cpuidle_suspend(133)` -> PSCI CPU_SUSPEND
`0xc4000001`, power_state `0x03000000`, entry `cpu_resume` (suspend-s1.md 3.6). The APM's SLEEP
sequence stops the TOP PLLs, the TOP bus and the oscillator, and takes MIF/DRAM down unless a
requester holds it (on this phone the never-booted CP is a standing MIF requester, suspend-s1.md
3.6b: the SoC sleeps, the MIF stays up; 4.9 only logs "MIF blocked"). Any return from the call is
an early wakeup ("return to originator", :368-371), whatever the PSCI code.

### 2.5 Wake and wakeup reason
- Wake sources in SYS_SLEEP (0x610 = 0xd00f7e7e, 0 = enabled): bit 0 EINT, bits 7, 8, 15, 20-27,
  29 (CP mailbox, CHUB/VTS). **The AP RTC (bit 1) is masked**; 4.9 has no AP RTC driver
  (`# CONFIG_RTC_DRV_S3C is not set`). Alarms wake through the PMIC RTC: alarm 0 raises PMIC
  INT2.RTCA0, the S2MPS18 pulls gpa0-1 low, an EINT.
- Resume: `exynos_pm_syscore_resume()` (:318): `cal_pm_exit(8)` or, after an early return,
  `cal_pm_earlywakeup(8)`, then `exynos_show_wakeup_reason()` (:196): WAKEUP_STAT (PMU 0x600);
  bit 0 -> the EINT_PEND bits not masked in 0x60c -> `log_wakeup_reason(gpio_to_irq())` (:83);
  other bits -> `wakeup_stat_irqno` SPIs (DT49 :4885). The watchdog syscore resume clears the PMU
  automatic reset disable again (`s3c2410_wdt.c:1051`).
- A wakeup event pending after syscore suspend: the PM core skips `.enter` (K49
  `kernel/power/suspend.c:401-415`). 4.9 then makes no firmware call after its `cal_pm_enter(8)`;
  its syscore resume runs `exynos_wakeup_sys_powerdown()` (`exynos-pm.c:318-323`) with the
  `is_early_wakeup` of the previous cycle (written only at :368), so `cal_pm_exit(8)` or
  `cal_pm_earlywakeup(8)` runs without CPU_SUSPEND. 4.9 does not always call CPU_SUSPEND after
  `cal_pm_enter()`.

### 2.6 The power key and the PMIC IRQ on 4.9
- Power key: `gpio_keys` `KEY_POWER` on gpa2-4, active low, `gpio-key,wakeup` (DT49 :13005-13009),
  pins `key-power` function 0xf (:338-342). Also Bixby (703, gpa0-6, wakeup), volume down gpa0-4,
  volume up gpa0-3 (:12978-13002). Wake bit 0x60c bit 20 (gpa2 eint_offset 0x08 * 2 + 4).
- PMIC IRQ: `s2mps18,irq-gpio = <&gpa0 1 0>`, `s2mps18,wakeup = "enabled"` (DT49 :8727-8728), pins
  `pmic-irq` pud 3 drv 3 (:406-411). `s2mps18_irq_init()` (`drivers/mfd/s2mps18_irq.c:240-300`):
  INT1M..INT7M = 0xff, nested IRQs, INTSRC_MASK 0xff then PMIC bit cleared, `IRQF_TRIGGER_LOW |
  IRQF_ONESHOT`; the thread reads INTSRC, then INT1..INT7 (clear on read) and dispatches.
  `rtc-s2mps18.c` requests RTCA0 (:997) and RTCA1 (alarm boot), `device_init_wakeup()` (:1047),
  alarm IRQ -> `rtc_update_irq()` + a 500 ms wakeup event (:612-623). Alarm enable =
  enable/disable of the nested IRQ (:351-363); set_alarm writes alarm 0 with all enable bits.

## 3. What 6.12 + integration-10 already has
- s2idle only: no `suspend_ops` registered in the ROM-RAM DTs (the S0/S1 exynos9810-pm node is
  absent), so `mem_sleep` offers only `s2idle`.
- Sensors S3 (sensors-s3.md 2.2): the generic exynos9810 EINT wake mask in pinctrl, armed by
  `samsung,eint-wakeup-mask-offset = <0x60c>` (present in the int10 trial and daily DTs): wake bits
  follow `enable_irq_wake()`, PMU 0x60c written in syscore suspend (read back, restored at resume),
  analog filter at suspend_late, digital at resume_early. HOST_REQ (gpa1-7) wake for the hub.
- The s2mps18 ACPM MFD and its RTC cell (time read; set_time and alarm 0 behind
  `samsung,rtc-write-enable`), with the sealed transport write policy (RTC block only).
- int10 r1: audio system suspend/resume (ABOX DSP stopped, pd-aud off) for any system sleep.
- The CAL SYS_SLEEP sequences (`cal_pm_enter/exit/earlywakeup`), the hotplug CAL hooks (used by
  S0), PSCI 0.1 CPU_SUSPEND id from the DT, the guarded CL0 watchdog with
  `samsung,keep-armed-in-suspend`.
- From the S1 branch (not in int10): S1c showed the CPU_SUSPEND path is entered as 4.9 does it and
  that EL3 returns -1 as its early return (3.6); two real sleeps went dark (r4, r7) because nothing
  could wake them (AP RTC masked/unused in SLEEP, power key on the digital filter, 3.7-3.10).

## 4. Gaps (what blocks real sleep today) and what sleep-1 does about each

| # | Gap in int10 | sleep-1 |
|---|---|---|
| G1 | no platform suspend ops, no deep state | `exynos9810-sleep.c`: deep = 4.9 SYS_SLEEP entry, default mem_sleep stays s2idle (core hook) |
| G2 | no wake source that works in SYS_SLEEP | gpio-keys power key (and Bixby) through the S3 mask; PMIC IRQ + PMIC RTC wake alarm behind S-RTC |
| G3 | USB: 4.9 never slept with a host attached | arbiter runs the request as s2idle while MAX77705 BC status says VBUS + SDP/CDP (or unknown); USB PHY isolation re-checked after the device suspend |
| G4 | UFS read-only guard rejects the suspend SSU (SLEEP 0x20 / POWERDOWN 0x30): **every system suspend fails while UFS is bound, s2idle too** | `crownlte,deep-sleep-link-off`: every system sleep uses spm_lvl 5 (4.9: POWERDOWN, link off, full init at resume); the guard passes exactly that SSU; deep refused unless UFS is bound and its PHY reads isolated |
| G5 | no display off path; DECON-F scans DRAM through the sleep | r1: the sleep driver reads DPU_STATUS/GLOBAL_CONTROL and vetoes deep while the display scans out; only the trial DTBs (`samsung,deep-display-retention-trial`) allow the checked DECON stop/restart (6.3) |
| G6 | TMU plugin not told about the sleep | the S1 AP_SUSPEND/AP_RESUME IPC, deep only; AP_RESUME failure latched |
| G7 | watchdog stopped by its suspend (int10) | `samsung,keep-armed-in-deep-suspend`: 4.9 behaviour for deep only (s2idle still stops it); routing repaired after a sleep |
| G8 | no wakeup reason for a deep sleep | WAKEUP_STAT/EINT_PEND decode into `/sys/kernel/wakeup_reasons` (4.9 rule) |
| G9 | no hotplug CAL hooks outside the S0 diagnostic | the S0 hooks in the sleep driver (cores stuck on = fault) |
| G10 | **real display off/on (panel, DSIM, DPU domain)** | **not done** (Sol R1-S3, design 6.3.1): until it exists a daily DT never sleeps deep with the display on |
| G11 | modem/CP | never booted on 6.12; CP_STAT checked as 4.9 ("CP reset" refuses); MIF stays up (higher sleep current, 3.6b) |
| G12 | G3D / Mali: the bound Mali platform driver **vetoes every system suspend** (s2idle and deep) from its PM notifier at PM_SUSPEND_PREPARE (`drivers/gpu/arm/exynos9810/mali_exynos9810_platform.c:67-74`, "G3D domain sleep handling not ported (stage 1)"), so with Mali bound no suspend reaches the sleep driver at all | **not fixed here** (Sol R2-S8): the GPU system-sleep handling is a separate fix, branch `crownlte-gpu-pm-1` (in progress), and it is a **prerequisite for T1-T3**. The SYS_SLEEP CAL sequence itself needs no G3D gate: CMU_G3D is in BLK_G3D's always-on part (6.4 below) |
| G13 | timekeeping: int10's only clocksource is the arch counter, flagged suspend-nonstop, but the system counter runs from the 26 MHz oscillator that the APM stops in SYS_SLEEP: BOOTTIME/REALTIME would miss every deep sleep | `arm,no-tick-in-suspend` on `/timer` (sleep1 dtsi): the sleep time comes from rtc0 = the PMIC RTC at resume (`drivers/rtc/class.c` rtc_suspend/rtc_resume, CONFIG_RTC_HCTOSYS_DEVICE "rtc0"), as 4.9 did with its MCT FRC clocksource (not suspend-nonstop). Cost: s2idle time is also accounted through rtc0 (1 s resolution, zero-mean error), as on 4.9 |

## 5. The sleep-1 design

### 5.1 One suspend request
1. `pm_suspend(PM_SUSPEND_MEM)` asks the **arbiter** (`suspend_set_mem_arbiter()`, new core hook in
   `kernel/power/suspend.c`). It reads the MAX77705 BC status (I2C), whether UFS is bound with the
   opt-in, whether the DPU has the stop opt-in, whether the TMU IPC is configured, whether the S3
   mask is armed, the latched faults, the backoff and `deep_allowed` (sysfs). Any veto runs this
   request as **s2idle** (logged when the veto set changes). The decision model is pure C in
   `include/soc/samsung/exynos9810-sleep.h` and host-tested (section 8).
2. Device suspend. Deep only: DPU stops DECON-F, TMU sends AP_SUSPEND, UFS suspends with SSU
   POWERDOWN + link off + PHY isolation, dwc3 powers its PHY off, gpio-keys/PMIC enable their wake,
   the watchdog is kept armed (60 s), audio stops the ABOX.
3. `.prepare` (after every `.suspend`): USB PHYs (PMU 0x72c, 0x704) and the UFS PHY (0x724) must
   read isolated, DECON-F stopped (if a DPU is bound), AP_SUSPEND acknowledged. Else -EBUSY.
4. late/noirq; pinctrl switches the wake banks to the analog filter; CPU1-7 go down through the CAL
   hooks.
5. Syscore suspend (ours runs first): CP_STAT, every non-boot core powered off (PMU), the display,
   the PHYs again, the OTG host role. Checks only: since deep-b (r16, section 17) SYS_SLEEP is no
   longer armed in syscore. Then pinctrl writes 0x60c (S3).
6. `.enter` (CPU0 alone, IRQs off, after every syscore): 0x60c must equal the mask pinctrl armed,
   with every `samsung,required-eint-wake-bits` bit enabled (power key; + PMIC in the -rtc DTB);
   watchdog, if running, armed with its reset and petted; no wakeup event pending. A stale CPU0
   GRP2 pending bit is cleared first (the arming enables CPU0's GRP2 interrupt and would forward
   it to the APM at once); if it does not clear, `cal-enter` refusal with nothing armed. Only then
   the 4.9 `exynos_prepare_sys_powerdown()` without the 0x60c write: IDLE_IP_MASK0..3 = all ones,
   0x610/0x614/0x618/0x644 = SYS_SLEEP column, `cal_pm_enter(8)`, read back (GRP2 enable of CPU0,
   INFORM0 = `CPU_INFORM_SLEEP` 0x4, 0x610 except its read-only bit 12), a last wakeup check, then
   `cpu_suspend()` -> PSCI CPU_SUSPEND `0xc4000001`/`0x03000000`/`cpu_resume`. A gate refusal
   before the entry writes nothing.
6a. Cancel before PSCI (`e9s_cal_cancel()`): a refused entry (CAL error or read back), a wakeup
   pending after the entry, or a `cpu_suspend()` that returns without the SMC. One line logs the
   reason and CPU0's hand-off as found (INFORM0, GRP2 enable/pending, EVENT_INT_EN_GRP2, 0x610);
   then CPU0's CAL core-on sequence (`cal_cpu_enable()`) clears INFORM0, CPU0's GRP2 enable and
   pending bits and its event enable, and a second line reads them back (`e9s_cpu0_disarm()`).
   Still armed (INFORM0 not 0, or GRP2 enable or event enable set) or the sequence failed: once
   more after an explicit GRP2 pending clear; still armed: fault `cpu0-disarm` (no further deep
   sleep this boot) and deep idle off for the boot (WFI only, so CPU0 never enters C2/CPD with the
   hand-off possibly armed); the thaw still runs. A failed sequence is also the fault
   `hotplug-hook`. No `cal_pm_earlywakeup()`: no system sleep ran, and replaying the CAL
   register snapshot can interfere with the secondaries' bring-up. The non-boot CPUs keep their
   hotplug-off state until PSCI CPU_ON. A refused entry or a missing SMC counts as the refusal
   `cal-enter`; a wakeup is neutral (aborted).
7. Back: through `cpu_resume` = slept; a return from the SMC = early wakeup (4.9 rule; PSCI 0 or -1;
   any other PSCI error latches a fault).
8. Syscore resume, after an SMC only: WAKEUP_STAT/2 and EINT_PEND read, `cal_pm_exit(8)` or
   `cal_pm_earlywakeup(8)`, masks rewritten (4.9 baseline), CPU0's hand-off reset and read back
   as in 6a (same retry and last resort; its line prints only when not clean), PMU 0x408/0x40c
   bit 24 cleared and read back (watchdog reset routing), wakeup reason logged. Without an SMC
   (cancelled or `.enter` not reached) it writes nothing.
   If `.enter` never ran, the suspend core's own record says why (`suspend_syscore_step()`, 6.1):
   a pending wakeup or pm_test "core" is neutral (aborted); a syscore suspend that ran after ours
   and failed (e.g. the pinctrl 0x60c write) is the late refusal `later-syscore-failed`, so a
   persistent failure gets the backoff instead of a retry loop. (Before deep-b fix2 this asked
   `pm_wakeup_pending()` a second time, which a counter-only wakeup no longer answers: ordinary
   wakeups went into the backoff.)
8a. Non-boot CPUs come back (`Enabling non-boot CPUs`); `.wake` checks that every CPU online at
   `.prepare` is online again. One that is not: fault `cpu-not-back` (no further deep sleep this
   boot) and the cycle is a thaw fault, never a sleep.
9. `.end`: the outcome (thaw fault / refused / slept / early / aborted by a wakeup event,
   `e9810_cycle_outcome()`) feeds the model: two late refusals in a row start a backoff (60 s,
   doubling to 1 h) during which requests run as s2idle; a sleep or early return resets it; a thaw
   fault leaves the streak alone. Faults (TMU AP_RESUME failed, DECON stop/restart failed, CAL exit
   failed, unexpected PSCI error, core stayed on, routing did not read back, CAL hotplug hook
   failed, a CPU not back, CPU0's hand-off not disarmed) end deep sleep for the boot.

### 5.2 Wakeup reasons (`/sys/kernel/wakeup_reasons/last_resume_reason`)
As 4.9: WAKEUP_STAT bit 0 -> each EINT_PEND bit not masked in that sleep's 0x60c -> its Linux IRQ
(`exynos9810_eint_wake_virq()`, new pinctrl export) -> `log_irq_wakeup_reason()`; other bits ->
the DT `samsung,wakeup-stat-irqno` SPI (the 4.9 table, host-test checked) -> its GIC mapping. The
IRQ core logs the same IRQ again when the wake-armed handler runs (the list keeps one entry). Only
when nothing maps is an abnormal reason logged (it would block IRQ reasons). An early return logs
nothing: the interrupt that ended the WFI fires right after and the IRQ core records it.
gpio-keys reports a short power press even if released before its handler runs (6.12 gpio_keys
`suspended` path), so Android sees KEY_POWER.

### 5.3 S1c lessons carried over
- Wake: no AP RTC (masked, as 4.9); power key with the analog filter (S3 does it at suspend_late);
  0x60c only from pinctrl (the S3 ownership rule); the PMIC IRQ for alarms (S-RTC).
- `no_console_suspend` in the trial DTBs: every line printed in process context up to the CPU
  freeze is in the DRAM console ring (`ramoops@fed10000`, read as `/sys/fs/pstore/pmsg-ramoops-0`
  from 4.9 after a forced restart: r4's ring survived a PINRESET). Since deep-b fix2 (section 18)
  the lines of syscore suspend/resume and `.enter` (interrupts off) reach the ring only after the
  return, before the first CPU_ON; a hang between the CPU freeze and the thaw leaves none of them.
- Watchdog in SLEEP: kept armed for deep (4.9), so a hang on the way down or up with TOP clocked
  resets in 60 s (shim bounce). 4.9 proves the CL0 watchdog does not reset a sleeping SoC (it is
  armed through every 4.9 sleep); r7's 13 dark minutes without a reset agree. If it does reset
  after ~60 s of a good sleep, that is failure signature F5 (section 11.4).
- USB: deep is never attempted with a host attached (G3); UFS: never unbound/link active (G4).
- No self-IPI, no AP RTC trail, no diagnostic stages in the daily path. The S1/S0 diagnostics stay
  in their own branch and DTBs; the sleep driver refuses to arm when the `samsung,exynos9810-pm`
  node is available, and pinctrl refuses to arm 0x60c when S1c is in the DT, so the two can never
  both own 0x60c or the suspend ops.

## 6. Changes by file

### 6.1 Core: `kernel/power/suspend.c`, `include/linux/suspend.h`
- `suspend_set_ops_mem_default(ops, deep_default)`: as `suspend_set_ops()` but keeps s2idle as the
  default mem_sleep unless asked (a `mem_sleep_default=` command line still wins). Plain
  `suspend_set_ops()` would make "deep" the default as soon as valid ops exist.
- `suspend_set_mem_arbiter(fn)`: `pm_suspend()` asks `fn` before every PM_SUSPEND_MEM request; only
  MEM can change, only to TO_IDLE. The `suspend entry (...)` line shows the state actually used.
- `suspend_syscore_step()` (deep-b fix2, section 18): what `suspend_enter()` did after
  `syscore_suspend()` in the cycle in progress: still suspending (a resume callback then runs from
  its error path: a later callback failed), skipped `->enter()` for a pending wakeup or for pm_test
  "core", or called `->enter()`. A syscore resume callback cannot ask `pm_wakeup_pending()` again:
  the core's check consumes a wakeup that only moved the event counters.
- Note: `.begin` and `.end` are also called for s2idle (platform_suspend_begin/resume_end without
  s2idle_ops); the sleep driver handles both.

### 6.2 `drivers/soc/samsung/exynos9810-sleep.c` (new, `CONFIG_EXYNOS9810_SLEEP`)
Node `samsung,exynos9810-sleep` (sleep1 dtsi). Probe refuses (s2idle only, logged) when: the
exynos9810-pm diagnostics are available; DT values differ from 4.9 (mode 8, PSCI 0xc4000001 from the
DT and the PSCI 0.1 ids, state 0x03000000, 0x610 first); no `required-eint-wake-bits`; the S3 mask
is not armed; DFD dump enabled; topology/MPIDR checks fail (S0 code); CAL not ready (defer).
sysfs on the device: `status` (counts, vetoes, refusals, faults, last deep cycle) and
`deep_allowed` (rw).

### 6.3 Display: the gate (sleep driver) and the retention trial (DPU)
**Gate (Sol R1-S2).** The sleep driver reads the display hardware itself, whatever the DPU driver
says (SBoot's adopt-mode scanout runs whether a driver is bound or not): PMU DPU_STATUS (0x4024)
and, only when the domain reads fully on, DECON-F GLOBAL_CONTROL through its own read-only mapping
(`reg-names = "decon"`). Scanning = DECON_EN_F or RUN_STATUS (4.9 decon_reg_stop leaves DECON_EN
with both clear); a domain in transition counts as scanning. Model:
`e9810_display_arbiter_ok()` / `e9810_display_late_ok()` (header, host-tested).
- arbiter: deep only if nothing scans out, **or** in the display retention trial (below) with a
  *bound* DPU driver that has the stop opt-in and no fault. An unbound/deferred DPU with scanout
  running is a veto, trial or not.
- `.prepare` and syscore: the hardware must read "not scanning" (refusal `decon-not-stopped`).
- `.end`: a DPU fault (stop or restart failed, state lost) latches the sleep fault and logs
  `deep cycle: the display was NOT restored`.

**R1-S3 choice: veto, plus a retention trial; the full off/on path is the next stage (6.3.1).** A
daily DT has no `samsung,deep-display-retention-trial`, so a running display always means s2idle
until the off/on path exists: deep is never allowed with the display not provably off and
restorable. Only the trial DTBs (`exynos9810-crownlte-romram-v23a-sleep1[-rtc]`, test T2) set the
property, to learn whether BLK_DPU keeps its state in SYS_SLEEP, with the stop/restart below.

**Retention trial (DPU, `samsung,stop-on-deep-suspend` on `decon_f`, deep only):**
- suspend: hw_lock held until resume, TE trigger masked, frames drained, 4.9 `decon_reg_stop`
  (DECON_EN_F off + global shadow update, RUN_STATUS 0 within 1/fps + 20 % + 5 ms, instant off on a
  timeout). Then up to 41 registers are recorded (`dpu_deep_snapshot()`): 16 DECON-F global/data
  path/DSIM connection/TE registers, the fb0 window block (12 words), the fb0 IDMA channel's
  IN_CON and IN_BASE_ADDR_Y, 7 DSIM0 configuration registers, the SysMMU enables (the IOMMU driver
  saves/restores the SysMMUs around system sleep: device links order it after the DPU stop and
  before the restart). A failed stop is undone at once and latches a fault.
- resume: only if every recorded register reads back unchanged, 4.9 `decon_reg_start` (saved
  DECON_EN/EN_F, global update, RUN_STATUS 1 within 20 ms), trigger restored, FRAME_COUNT must
  advance within 200 ms. Otherwise nothing is written, a fault is latched (deep off for the boot)
  and **resume returns -EIO** (the PM core reports the failure; no silent success): the panel keeps
  its last picture until a reboot.
- `exynos9810_dpu_deep_capable()` / `exynos9810_dpu_deep_state()` for the sleep driver.

#### 6.3.1 Next stage: the 4.9 display off/on path (design, not in sleep-1)
Needed for a daily deep sleep with a working screen. 4.9 (`dpu_9810/decon_core.c`, `dsim_drv.c`,
the S6E3HA8 panel driver) around every system sleep, triggered by the screen-off blank:
1. off: panel `DISPLAY_OFF` (0x28), wait one frame, `SLEEP_IN` (0x10), wait 120 ms (panel
   datasheet/4.9 timing); DECON `decon_reg_stop` + `decon_reg_reset`; DSIM: LP-11, clock lane off,
   DSIM SW reset, D-PHY off (PMU MIPI PHY control); DPP channels stopped; SysMMU suspended; panel
   rails off (ELVDD/VCI via the panel PMIC/GPIO as 4.9's `panel_power_off`); pm_runtime put ->
   genpd turns BLK_DPU off.
2. on (unblank, after resume): BLK_DPU on, clocks, SysMMU resume (page table), D-PHY on + DSIM
   init (clock/lane timing, the 4.9 `dsim_reg_init` table for this panel), panel rails on + reset
   GPIO sequence, panel init sequence (SLEEP_OUT, 120 ms, the crown_a3_s0 init table, DSC/PPS,
   brightness from panel_bright), `DISPLAY_ON`, DECON init from the saved configuration (DSC,
   outfifo, splitter, data path, TE trigger, window/DPP of the last commit), first frame.
3. Port plan: reuse int7's adopt-mode knowledge (panel_ro/panel_recovery already send DCS sleep
   in/out and the key sequences; panel_bright owns brightness; dsim_cmd has the command path), add
   the DSIM/DECON init from 4.9 register by register, hook fb blank (FB_BLANK_POWERDOWN/UNBLANK
   from the HWC), and make the sleep gate's "display off" condition the DPU domain reading off.
   Owner-gated trial of its own (panel power sequencing is a hardware risk).

### 6.4 UFS: `drivers/ufs/host/ufs-exynos9810.c`, `drivers/ufs/core/ufshcd.c`
`crownlte,deep-sleep-link-off` on the UFS node:
- **Every** opted-in system sleep (s2idle and deep, Sol R1-S1) uses `spm_lvl` = UFS_PM_LVL_5
  (device POWERDOWN, link OFF), 4.9's level (`ufshcd_parse_pm_lvl_policy()` default; 4.9 had no
  runtime PM: `CONFIG_PM_RUNTIME` unset, so its rpm level 2 never applied). Resume does the full
  reset/init (`ufshcd_reset_and_restore()` -> device reset with the VCC cycle -> link startup), as
  4.9's link-off resume. The previous `spm_lvl` comes back at `.complete` (or a failed `.prepare`).
- The vendor suspend callback asserts the device reset and isolates the PHY (4.9
  `__exynos_ufs_suspend()`) **only when the link is off** (`ufs-exynos9810.c:1026`): a link kept
  in HIBERN8 or active (runtime PM, any other level) keeps the device out of reset and the PHY on.
- `.prepare` of every system sleep sets `hba->crownlte_sys_pm`; the read-only guard then passes
  exactly `START STOP UNIT` POWERDOWN (0x30), IMMED/LOEJ/START 0, no data, while a PM op is in
  progress (`ufshcd.c:3054`; SLEEP 0x20 is no longer needed and stays refused). No data is written;
  resume sends ACTIVE (0x10), always allowed. Runtime PM is unchanged.
- Without the property: int10 behaviour, i.e. every system suspend still fails with UFS bound
  (gap G4; the int10 daily DTB inherits it).

G3D (gap G12): S0 refused when EMBEDDED_G3D_STATUS was off because the SYS_SLEEP save list reads
CMU_G3D unconditionally. `embedded_g3d_off` (`cal-if/exynos9810/flexpmu_cal_local_exynos9810.h:
486-491`) writes CMU_G3D (PLL_CON0/2_PLL_G3D, MUX_CLKCMU_EMBEDDED_G3D_USER) **after** the domain
status reads off, and the vendor table conditions every gated block (AUD, VTS, MFC, ...) on its
status but not CMU_G3D/SYSREG_G3D: they are in BLK_G3D's always-on part. No G3D gate in the sleep
driver, so a G3D domain that Mali runtime-powered off does not block the SYS_SLEEP entry.
**But (Sol R2-S8) the Mali platform driver itself blocks every system suspend while it is bound**:
`xg_pm_notify()` returns NOTIFY_BAD for PM_SUSPEND_PREPARE (`mali_exynos9810_platform.c:67-74`),
because its stage 1 does not port the 4.9 G3D domain off/on around a sleep (cal_pd_control with the
PMIC request and the DTZPC SMC) and kbase would touch GPU registers at resume. Every
`echo mem > /sys/power/state` then fails at `suspend_prepare()` before `.begin`, the arbiter
runs but nothing else of sleep-1 does (no s2idle either). That GPU fix is separate (branch
`crownlte-gpu-pm-1`, in progress, no GPU code here) and is a prerequisite for T1-T3. Until it is
merged, a trial of sleep-1 needs that branch merged in (a later integration) or a DT with the Mali
node disabled (not packed here: int10 binds Mali).

### 6.5 TMU: `drivers/thermal/samsung/exynos9810_acpm_tmu.c`
The S1 commits c7d686f3b + ee342ee79 (cherry-picked, `samsung,suspend-ipc`), changed to send
AP_SUSPEND only before a deep sleep (and AP_RESUME only after one); s2idle sends nothing (int10).
New `exynos9810_acpm_tmu_suspend_configured()` for the arbiter.

### 6.6 Watchdog: `drivers/watchdog/s3c2410_wdt.c`
`samsung,keep-armed-in-deep-suspend`: the existing keep-armed path (60 s, reset enabled, reload
refused once petting stopped) only when `pm_suspend_target_state == PM_SUSPEND_MEM`; s2idle stops
the counter as int10 does (nothing pets it in s2idle).

### 6.7 pinctrl and MUIC
- `pinctrl-exynos.c`: `exynos9810_eint_wake_query()` (the armed RAM mask) and
  `exynos9810_eint_wake_virq()` (wake bit -> Linux IRQ, bank, pin). Read only; nothing else changes.
- `exynos9810-max77705-muic.c`: `exynos9810_max77705_bc_status()`, a fresh I2C read of BC_STATUS
  (0x08). Read only.

### 6.8 DT (`exynos9810-crownlte-sleep1.dtsi`, the two trial DTS)
gpio-keys (power gpa2-4 + Bixby gpa0-6 wakeup, volume down gpa0-4, volume up gpa0-3, active low,
pins as 4.9), the sleep node, the DPU/TMU/UFS/watchdog properties, `arm,no-tick-in-suspend` on
`/timer` (G13), `no_console_suspend`. The -rtc
DTS adds the PMIC interrupt (`interrupts-extended = <gpa0 1 IRQ_TYPE_LEVEL_LOW>`, pins gpa0-1
function 0xf pud 3 drv 3), `samsung,rtc-wake-alarm` and requires wake bit 1 too.

Wakeup-reason tables on the sleep node (diagnostic only; they name the wakeup reason in the log
and change no wake mask):
- `samsung,wakeup-stat-irqno`: optional, exactly 32 cells, WAKEUP_STAT (PMU 0x600) bit N -> GIC
  SPI (0 = none, bit 0 is the EINT summary); 4.9's `wakeup_stat_irqno`. Missing: the other bits
  log as `WAKEUP_STAT bit N`. Another cell count refuses the driver (section 5.2, unchanged).
- `samsung,wakeup-stat2-irqno` (23.3, 23.7): optional, 1 to 32 cells, WAKEUP_STAT2 (PMU 0x640)
  bit N -> GIC SPI, 0 = none, each at most 987 (INTID 1019); 4.9's `extra_wakeup_stat_irqno`
  `wakeup_stat4`, `<100 98 35 422 422 108>`. Missing, empty, more than 32 cells, unreadable or
  an SPI above 987: one warning (`samsung,wakeup-stat2-irqno missing or invalid (<n>):
  WAKEUP_STAT2 bits are logged raw`), no bit maps to an IRQ, and the driver probes on. Checked by
  `e9810_wakeup_stat2_table()` (host test). The bits without a Linux IRQ are logged together in
  one line, `wakeup: WAKEUP_STAT2 <status>: bits <mask> have no Linux IRQ` (23.8).

## 7. OWNER GATE S-RTC: the PMIC RTC as the alarm RTC (sleep1-rtc DTB only)

**Do not run the sleep1-rtc pack before the owner's explicit go.** It writes PMIC registers. The
sleep1 pack writes none: its PMIC node is int10's (RUDR latch strobe only, unchanged).

Opt-in: `samsung,rtc-wake-alarm` on the `s2mps18-pmic` node. The driver reads RTC UPDATE before
sealing, then seals the transport policy (`acpm_mfd.c`, once per boot) with exactly:

| Block / reg | Name | Values written | When | Why it is reversible |
|---|---|---|---|---|
| RTC 0x02 | UPDATE | probe base \| RUDR (0x01) or \| AUDR (0x10); base = value read at probe without RUDR/WUDR/FREEZE/AUDR, so WAKE (bit 3) and every static bit keep their value. WUDR and FREEZE refused | before each time/alarm read (RUDR) and after each alarm write (AUDR) | strobes are self-clearing commit/latch bits; the static part is written back unchanged |
| RTC 0x0c-0x12 | A0SEC..A0YEAR (alarm 0) | the alarm time (binary, 24 h, one-hot weekday as 4.9) with bit 7 (enable) set on all seven or none | rtc set_alarm / alarm_irq_enable (alarmtimer, Android alarms) | alarm 0 is overwritten by every later set_alarm; 4.9 owns and rewrites it the same way; disabling clears the enables. Alarm 0 is not the power-on alarm (that is alarm 1 + WAKE, never written) |
| PMIC 0x07, 0x09-0x0d | INT1M, INT3M..INT7M | 0xff | probe; shutdown | interrupt masks only gate the PMIC IRQ output; 4.9 writes all of them at every boot (`s2mps18_irq_init()`), a PMIC power cycle resets them |
| PMIC 0x08 | INT2M | 0xff, then 0xfb (only RTCA0 unmasked) | probe; 0xff on failure, at shutdown and before the IRQ is released (failed probe/unbind) | same |
| TOP 0x02 | INTSRC_MASK | 0xff, then 0xfe (PMIC source unmasked = the 4.9 value) | probe; 0xff on failure, at shutdown and before the IRQ is released | same |

r1 (Sol R1-S4/S6/S7):
- A managed cleanup installed right after a successful IRQ setup (`s2mps18-acpm.c:462`) runs before
  devres frees the IRQ: IRQ disabled, every source masked (0xff values above), so a later probe
  failure (e.g. the MFD cell) or an unbind never leaves PMIC sources unmasked.
- Wake: if `enable_irq_wake()` fails while wake is requested (`device_may_wakeup`), the PMIC
  suspend returns the error (the suspend is refused) and `wake_lost` is latched until a later arm
  succeeds; while it is set (or the IRQ is not armed/disabled after failures),
  `s2mps18_acpm_rtc_alarm_ok()` is false and the RTC cell refuses *enabled* alarms with -EIO
  (`rtc-s2mps18-acpm.c:181`), so no caller holds an "accepted" alarm that cannot wake the phone
  (the alarmtimer then keeps the system awake and fires it from its hrtimer). `irq_stats` shows
  `wake_lost`.
- r2 (Sol R2-S1): the latch cannot block its own recovery. Before accepting an enabled alarm the RTC
  cell calls `s2mps18_acpm_wake_recover()` (`rtc-s2mps18-acpm.c:188`, `s2mps18-acpm.c:491`): while
  `wake_lost` is set, one `enable_irq_wake()` immediately undone by `disable_irq_wake()` (depth
  balanced; the arm for a sleep stays the PMIC suspend callback's), and `wake_lost` cleared on
  success. So alarmtimer_suspend()'s alarm is accepted as soon as the arm works again, without
  having to reach the PMIC suspend first; if it still fails, the alarm is refused as before.
  `wake_mutex` serializes the retry with the suspend/resume callbacks (`irq_wake_on`, `wake_lost`).
- Unhooking the RTC alarm callback waits for a running IRQ thread (`synchronize_irq()`,
  `s2mps18-acpm.c:323`) before the RTC data can be freed.

- Every mask write is read back (mismatch: everything masked again, no wake alarms); every alarm
  write is read back through an RUDR latch (mismatch: -EIO and the alarm enables are cleared).
- The transport refuses any other TOP/PMIC/RTC register or value (`acpm_mfd_irq_mask_write_ok()`
  and the exact UPDATE rule), whoever calls. Never written: the RTC time (still behind
  `samsung,rtc-write-enable`, off), alarm 1, WTSR/SMPL, CTRL, CAPSEL, OSCCTRL, PWRONSRC/OFFSRC, CTRL1-3
  (power-off/reset/PWRHOLD), any buck or LDO register.
- Reads with a side effect: the PMIC IRQ handler reads INT1..INT7 (clear on read), exactly as 4.9's
  handler. Nothing else in 6.12 uses them.
- IRQ: gpa0-1 level low, threaded oneshot. A failed read sleeps 100 ms (line stays masked); 50
  failures in a row disable the IRQ for the boot (no storm). `irq_stats` in sysfs.
- Wake: the PMIC device enables `irq_wake` at suspend (S3 then clears 0x60c bit 1), the RTC cell is
  wake-capable only when the IRQ is armed, so the alarmtimer (Android `AlarmManager`) uses it.

## 8. Host tests
`tools/testing/crownlte/e9810-sleep-test.sh` (extracts the `e9810-sleep-pure` block of the header,
`-Wall -Wextra -Werror`): USB predicate over BC_STATUS values, every veto alone and all together,
directed backoff cases (1 refusal: none; 2: 60 s; doubling; 1 h cap; abort/s2idle neutral; sleep and
early return reset; faults latched), a 200 000-step random model with invariants (fault latch, streak,
backoff values 60 s * 2^k or 1 h, no backoff before 2 refusals, veto <-> state), the wake-mask rule,
the EINT decode (power key = 0x60c bit 20, PMIC bit 1, HOST_REQ bit 15) and the dtsi
`samsung,wakeup-stat-irqno` against the 4.9 table. Result: section 10.

## 9. Every hardware write and its gate

| Where | Register | Value | Gate |
|---|---|---|---|
| `.enter` (deep) | PMU 0x610, 0x614, 0x618, 0x644 | 4.9 SYS_SLEEP column (DT) | sleep node + arbiter + `.prepare` + syscore + `.enter` checks, no wakeup pending |
| same | PMU IDLE_IP_MASK0..3 (0x3f0..0x3fc) | 0xffffffff (4.9) | same |
| same | `cal_pm_enter(8)` sequence (INTR_GEN GRP2 enable CPU0, PMU INFORM0 0x4 = `CPU_INFORM_SLEEP`, EVENT_INT_EN_GRP2, CAL save list) | 4.9 table | same; read back |
| `.enter` cancel (deep) | `cal_cpu_enable(CPU0)` (INFORM0 0, CPU0 GRP2 enable/pending and event enable off) | CAL core-on | refused entry, wakeup after the entry, or no SMC; read back (5.1 step 6a) |
| syscore resume (deep) | `cal_pm_exit(8)` / `cal_pm_earlywakeup(8)`, masks again, `cal_cpu_enable(CPU0)` | 4.9 | after every SMC |
| same | PMU 0x408, 0x40c bit 24 | 0 (reset routed, 4.9 watchdog syscore resume) | only after an SMC; read back, fault on mismatch |
| CPU hotplug (any) | `cal_cpu_disable/enable`, `cal_cluster_disable/enable`, INTR_GEN GRP2 pending clear of the dying core | 4.9 / S0 | sleep driver armed |
| syscore (deep) | PMU 0x60c | the S3 mask | pinctrl (S3, unchanged) |
| suspend_late/resume_early | ALIVE FLTCON | 0x80 / 0xc0 | pinctrl (S3, unchanged) |
| DPU suspend/resume (deep) | DECON HW_SW_TRIG_CONTROL (trigger mask), GLOBAL_CONTROL DECON_EN/EN_F, SHADOW_REG_UPDATE_REQ bit 31 | 4.9 decon_reg_stop/start | `samsung,stop-on-deep-suspend`; restart only if registers retained |
| TMU suspend/resume (deep) | ACPM IPC AP_SUSPEND / AP_RESUME (no register) | 4.9 | `samsung,suspend-ipc` |
| UFS system suspend | SSU SLEEP/POWERDOWN through the guard; deep: link off + PHY isolation (driver, as before) | 4.9 spm_lvl 5 | `crownlte,deep-sleep-link-off` |
| watchdog suspend (deep) | WTCON/WTDAT prescaler/timeout (existing keep-armed path) | 60 s | `samsung,keep-armed-in-deep-suspend` |
| gpio-keys probe | gpa0-3/4/6, gpa2-4 CON = EINT, EINT_CON edge, mask/unmask | generic gpio-keys | sleep1 dtsi |
| PMIC (S-RTC) | section 7 | section 7 | `samsung,rtc-wake-alarm`, owner go |

Read only: MAX77705 BC_STATUS (I2C), PMU 0x038/0x600/0x640/0x60c/0x704/0x724/0x72c/0x2004-0x203c/0x4044,
GPIO_ALIVE EINT_PEND, DECON/DSIM registers.

## 10. Build results, artifacts, hashes
- `make O=/mnt/ssd/sleep/out ARCH=arm64 LLVM=-18 Image` with `crownlte-sleep1.config`
  (= `crownlte-int10.config` + `CONFIG_EXYNOS9810_SLEEP=y`): 0 warnings outside the pre-existing
  bcmdhd ones; a re-make at the doc commit compiles nothing.
- W=1 (forced) on every changed object: 0 warnings (kernel/power/suspend.o, exynos9810-sleep.o,
  exynos9810-max77705-muic.o, pinctrl-exynos.o, exynos9810_acpm_tmu.o, s3c2410_wdt.o, ufshcd.o,
  ufs-exynos9810.o, decon_drv.o, s2mps18-acpm.o, rtc-s2mps18-acpm.o, acpm_mfd.o).
- Host test `tools/testing/crownlte/e9810-sleep-test.sh`: 55 checks, 0 failures.
- Image `59dd909e862245393f07fb3a63fe5ffe5ca4c06b216dbcebcda34800e7aa2630`, config
  `dcceff371fcbcab94c478f1427a654a1e662c92d5c13541235bde0b13cf2c708` (KO `/mnt/ssd/sleep/ko`).
- DTB `exynos9810-crownlte-romram-v23a-sleep1` `c72da460071e8b66b1b48f1691e05ced78c36aa0d01d5c2ecd5342641594b4f0`;
  decompiled delta vs int10 r4 (89981283): model, bootargs + `no_console_suspend`, the sleep node,
  gpio-keys + 3 pin groups, decon_f/acpm-tmu/ufs/watchdog/timer properties; nothing else.
- DTB `...-sleep1-rtc` `1940e79e92ac33679f7ec2dd6fa4d17e8a9f4117fd9f3df2cfa2ae721687c449`; delta vs
  sleep1: model, PMIC `samsung,rtc-wake-alarm` + interrupt + pinctrl, one pin group, required wake
  bits 0x100002 (plus consistent auto-phandle renumbering).

## 11. Test plan (when tests resume)

**Prerequisite (Sol R2-S8, G12):** the GPU system-sleep fix (`crownlte-gpu-pm-1`) merged with
sleep-1, or every suspend below fails at once with `mali ... system suspend refused: G3D domain sleep
handling not ported (stage 1)` (`PM: ... Some devices failed` / `suspend_prepare` -EBUSY). The r2
packs are int10-based and still bind Mali: they cannot pass T1-T3 as packed; they are the sleep-1
build for review and for the merge.

Vehicle: ROM-RAM RECOVERY as int10 (shim bbea959, ramdisk build-37). The ACM serial log needs the
cable; **deep sleep is vetoed while a USB host is attached**, so deep tests are started with a
delayed command and the cable pulled. Lineage's own suspend works too once the screen is off and no
wakelock is held.

### 11.1 T1: s2idle with power key wake (no owner gate)
1. Boot sleep1 as int10 (READY/PROBE/START). Expect: `gpio-keys` input device (4 keys),
   `exynos9810 EINT wake: armed`, `sleep: ... armed: deep = SYS_SLEEP ... default mem_sleep
   s2idle`, `display: deep only while nothing scans out, or ... DISPLAY RETENTION TRIAL`, `deep
   system sleep stops DECON-F`, UFS `system sleep: spm_lvl 5 (device POWERDOWN, link OFF ...)`,
   `deep system sleep keeps it armed (timeout 60 s); s2idle stops it`, TMU `system PM:
   AP_SUSPEND/AP_RESUME`. `cat /sys/power/mem_sleep` = `[s2idle] deep`;
   `.../exynos9810-sleep/status` line `display domain_on 1 scanning 1 ... retention_trial 1`.
2. `getevent -l`: press power, vol up/down, Bixby: one press/release each.
3. `adb shell 'nohup sh -c "sleep 15; echo mem > /sys/power/state" >/dev/null 2>&1 &'`, keep the
   cable in (s2idle anyway). PASS: `PM: suspend entry (s2idle)`, UFS SSU POWERDOWN accepted (no
   `diagnostic rejects SCSI opcode 1b`), at resume the UFS full reset/init (`vcc off/on`,
   `device reset done`, link startup) and then normal reads (no `hibern8 exit failed`, no
   error-handler reset), resume on a power press within 1 s,
   `last_resume_reason` names the gpio-keys IRQ, KEY_POWER seen by Android, `suspend exit`.
4. Again with Lineage's own suspend (screen off, wait 60 s): `cat /sys/kernel/debug/suspend_stats`.

### 11.2 T2: deep sleep, power key wake, cable unplugged (owner present)
1. As T1, then `echo deep > /sys/power/mem_sleep` and
   `nohup sh -c "sleep 25; echo mem > /sys/power/state" &`; pull the cable within 20 s.
2. Wait 3 min (longer than the 60 s watchdog), press power once.
3. Reconnect, read the log/ring. PASS lines, in order: `deep request: deep allowed`, `PM: suspend
   entry (deep)`, DPU `deep suspend: DECON-F stop ... RUN_STATUS 0 (stopped)`, TMU `AP_SUSPEND ...
   ack`, UFS link off, `Disabling non-boot CPUs`, `exynos9810 EINT wake: PMU 0x60c ... -> ...`
   (bit 20 clear), `sleep: deep: CPU_SUSPEND fn=0xc4000001 state=0x3000000 0x60c=...` (last line
   before the call), then after the press: `deep resume: DECON-F restart ... RUN_STATUS 1 ...
   FRAME_COUNT a -> b` (b > a), `sleep: deep cycle: slept ... WAKEUP_STAT=0x1 ... EINT_PEND ...
   0x10 ...` (gpa2 bit 4), `last_resume_reason` = the power key IRQ, screen usable, touch works.
   `cat /sys/devices/platform/exynos9810-sleep/status`: `slept 1`. Timekeeping (G13): note the
   wall-clock time when the cable is pulled and when power is pressed; `cat /proc/uptime`
   (CLOCK_BOOTTIME, Android's elapsedRealtime) and `date` read before and after must have advanced
   by the real elapsed time within ±2 s; the `deep cycle: ... N ms` value is the CNTPCT delta
   (~0 ms if the counter stopped, as expected).
4. Then a second sleep with the cable in: `deep request: s2idle instead, vetoes usb-host`.
5. If the DPU resume reports lost registers or no restart (F6/F7, resume -EIO): deep stays off for
   the boot (`fault latched: decon-stop-restart`), the display needs a reboot. That outcome means
   6.3.1 (the display off/on path) is required before any daily deep sleep; a pass means the
   retention trial may become the interim daily path only by a separate owner decision.

### 11.3 T3: deep sleep woken by the PMIC RTC alarm (OWNER GATE S-RTC + owner present)
1. sleep1-rtc pack. Expect at probe: `PMIC IRQ masks at probe: INTSRC_MASK .. INT1M..INT7M ..`
   (record them), `PMIC IRQ armed on irq N ... INT2M 0xfb ... INTSRC_MASK 0xfe`, RTC `... + alarm 0
   (no set_time), wake alarms through the PMIC interrupt`, `write policy sealed: ... exact=1 ...
   irq_masks=1`.
2. Awake alarm: `echo +10 > /sys/class/rtc/rtc0/wakealarm` (wait 15 s): `PMIC interrupt: ...
   (RTC alarm 0)`, `irq_stats` alarms 1.
3. Deep: `echo deep > /sys/power/mem_sleep; echo +120 > /sys/class/rtc/rtc0/wakealarm;
   nohup sh -c "sleep 25; echo mem > /sys/power/state" &`, pull the cable, do not touch.
   PASS: back at ~120 s, `WAKEUP_STAT=0x1`, EINT_PEND gpa0 bit 1, `last_resume_reason` = the
   s2mps18-irq IRQ, `PMIC interrupt ... (RTC alarm 0)`.
4. `cat .../s2mps18-pmic/irq_stats`; reboot normally (shutdown masks everything again).

### 11.4 Failure signatures
| # | Seen | Meaning / next |
|---|---|---|
| F1 | `deep request: s2idle instead, vetoes ...` | a gate as designed (usb-host with the cable in, ufs if UFS not bound/probed, ...) |
| F2 | `deep refused: ...` then `deep cycle: refused: <reason>` | late gate; two in a row start the backoff (`backoff armed`) |
| F3 | `deep cycle: early return psci=-95` | 4.9 early wakeup: an interrupt was pending; check GICD pending in the ring |
| F4 | last ring lines the core's CPU freeze (`CPUn killed`), no `deep:`/`deep undo:` line after them, phone dark, no reaction to power | between the freeze and the thaw: slept and no wake (EINT not latched?), firmware hang, or a hang in syscore/`.enter`. Since deep-b fix2 the `deep: CPU_SUSPEND` line prints after the return (section 18), so it no longer marks the SMC; force restart, read the ring from 4.9 |
| F5 | phone resets ~60 s after the F4 lines, shim bounce | the CL0 watchdog counts in SYS_SLEEP (or a hang with TOP clocked): repeat without `keep-armed-in-deep-suspend` to tell them apart |
| F6 | `deep resume: BLK_DPU (DECON-F/DSIM0) lost its registers` | slept and woke fine, display not restorable in adopt mode: deep sleep needs the display track (G10); the fault keeps the rest of the boot on s2idle |
| F7 | `deep resume: DECON-F restart ... NOT restarted` | registers kept but no frames: same as F6 for this boot |
| F8 | UFS errors / `ufshcd ... reset` after a deep resume | link-off resume path; s2idle keeps working, report |
| F9 | `fault latched: ...` | deep off for the boot (s2idle only), by design |
| F10 | `PMIC interrupt: ... handler runs in a row ...` | S-RTC transport failing; IRQ disabled after 50 |
| F11 | last line `psci: CPUN CPU_ON call` | hang in the EL3 CPU_ON call for that CPU (section 17). Last line `thaw: cpuN CPU_ON next ...` alone: hang in the hotplug work between the prepare hook and the call (`irq_lock_sparse()`, ...), not in EL3 |
| F12 | last line `psci: CPUN CPU_ON returned 0` (or a later line of that CPU's bring-up) | the secondary did not finish its boot and the control CPU did not get back: no NOT online line, since that needs the control CPU to reach `.wake` (section 17) |
| F13 | `thaw: cpuN NOT online: ...` then `thaw: done, N of 8 CPUs online: INCOMPLETE ...` | the control CPU got back but that CPU did not come online (CPU_ON refused, boot failed or timed out): fault `cpu-not-back`, s2idle for the boot; the NOT online line says whether its STARTING hook ran and returned (section 18) |
| F14 | `deep undo: disarm (...) ... NOT DISARMED: ...` | CPU0's SYS_SLEEP hand-off read back armed after two resets: fault `cpu0-disarm`, deep idle off (WFI only) and s2idle for the boot (section 18) |

### 11.5 Recovery
- Dark phone: Power + Vol Down (PINRESET; the shim bounces to Lineage). Then on 4.9:
  `/sys/fs/pstore/pmsg-ramoops-0` = the 6.12 console ring (has every line up to the SMC thanks to
  `no_console_suspend`). Restore bright RECOVERY (8763860c) as usual.
- Watchdog reset: shim bounce to Lineage on its own; same ring.
- Display dead after a wake (F6/F7): the system runs; reboot from adb or hold power.
- S-RTC: a later 4.9 boot rewrites every PMIC mask at its probe; alarm 0 is rewritten by the next
  alarm; nothing else was touched.

## 12. Staged plan
1. sleep-1 build + Sol review (this branch).
2. T1 (no gate) -> T2 (owner present) -> T3 (owner go S-RTC + present).
3. If F6: display off/on track (panel sleep-in/out via the panel driver, DSIM/DECON re-init from the
   adopt state or a proper DPU power cycle) before any daily use of deep.
4. Daily DTB: int10 daily + sleep1 dtsi (+ S-RTC if T3 passed), mem_sleep default deep only after a
   week of T-style runs; s2idle stays the fallback for every veto.
5. Later: CP/modem state (MIF down), USB connected sleep (4.9 USBL2 mode 12 is for OTG host only),
   battery/charger IRQ wake (MAX77705), Wi-Fi/BT host-wake through the S3 mask.

## 13. Commits, artifacts, packs
Branch `crownlte-sleep-1` on int10 r4 4bce5d125:
930fe65af, 6688f141c (cherry-picks of S1 c7d686f3b, ee342ee79: TMU AP_SUSPEND/AP_RESUME IPC),
4ce8227ad (PM core hook), 080bbd807 (TMU deep only), 6d30d4bb7 (model header + host test),
8c663aebe (pinctrl exports), ee4d4a468 (MUIC BC status), 52336f441 (watchdog deep only),
69de494bd (UFS), 751325ea6 (DPU), 7cde4b8ed (sleep driver), 5af9a8222 (PMIC IRQ + RTC wake
alarm, S-RTC), 5dc0abfa4 (DTBs + config), 292fb75e6 (this document), then this artifacts update.

Packs (`/mnt/ssd/sleep/pack-sleep1.sh`, pattern of int10-r4; shim bbea959, ramdisk build-37
8c6bdaee, parent a8198be0, restore RECOVERY 8763860c), built at 292fb75e6:

| Pack | recovery.img | manifest.json | loader | PC copy |
|---|---|---|---|---|
| gekko `rom-ram/pack-romram-sleep1` | `503aa51268fe637f98240fa9db9abf7909c8dd24e6550fc45cbaca9d84724913` | `e0b09898...` | 3d2c8d78 | `C:\Users\Patrick\tools\trial-romram-20261104\sleep1\` |
| gekko `rom-ram/pack-romram-sleep1-rtc` (**S-RTC**) | `071d419cad8b23275838a147f1cc9bf2233859f06a18ebc5122ed961dd6c2a86` | `3618fc21...` | 6c9eb3ae | `...\sleep1-rtc\` |

Each PC folder has recovery.img, manifest.json, SHA256SUMS and PROVENANCE.txt.

## 14. Risks
- R1 (high, T2 only): BLK_DPU state through SYS_SLEEP unknown (F6). Only the retention-trial DTBs
  can hit it: checked (41 registers), fault latched, resume -EIO, system keeps running; the display
  stays dead until reboot in that boot. A daily DT vetoes deep while the display is on (r1).
- R2: the firmware may still hang on the way down with something not 4.9-like (r4/r7 were dark for
  other reasons, so this is untested): kept-armed watchdog + ring + O1.
- R3: UFS resume from link off (6.12 `ufshcd_reset_and_restore()` with the VCC cycle) is untested on
  this host and now runs at **every** opted-in system resume, s2idle too (r1, as 4.9): T1 checks it
  first, without any deep sleep.
- R4: the arbiter's USB rule is conservative (VBUS with charger type 0 = host): some chargers may keep
  the phone on s2idle; never the other way.
- R5: `required-eint-wake-bits` refuses deep if userspace disables wakeup on the power key
  (late refusal + backoff, s2idle continues).
- R6: holding the DPU hw_lock across the sleep blocks commits/panel work until resume (deep only).
- R7: S-RTC: a PMIC mask value at probe that 4.9 did not leave (logged) is replaced by the 4.9
  values; a stuck-low PMIC line with failing reads disables the IRQ after 50 tries.
- R9: G13 assumes the system counter stops in SYS_SLEEP; if it does not, `arm,no-tick-in-suspend`
  only costs precision (rtc0 instead of the counter). If rtc0 cannot be read at suspend/resume,
  sleep time is lost: T2 checks `date` and `cat /proc/uptime` vs a stopwatch, and the
  `deep cycle: ... N ms` line (CNTPCT delta: ~0 ms = the counter stopped).
- R8: The core hook is a kernel/power change (two small functions); `pm_suspend()` callers other
  than sysfs/autosleep get the same arbitration.
- R10 (r1): with the S-RTC DTB, a PMIC wake that cannot be armed refuses every suspend and every
  enabled alarm (correct but costs battery); `irq_stats` `wake_lost 1` shows it.

## 15. Sol R1 (CHANGES) and r1

| # | Finding | r1 change |
|---|---|---|
| R1-S1 should | s2idle SLEEP/HIBERN8 met the vendor suspend (device reset + PHY isolation) with no reset release before the HIBERN8 exit | every opted-in system sleep uses spm_lvl 5 = 4.9 (POWERDOWN, link off, full init at resume) (`ufs-exynos9810.c:1264`); the vendor suspend resets/isolates only with the link off (`:1026`); the guard passes only SSU POWERDOWN (`ufshcd.c:3054`). 6.4 |
| R1-S2 should | an unbound DPU counted as safe, arbiter and late check | the sleep driver reads PMU DPU_STATUS and DECON-F GLOBAL_CONTROL itself (`exynos9810-sleep.c:493`, new `decon` reg + `samsung,dpu-pmu-status`, required); arbiter (`:539`), `.prepare` (`:666`) and syscore (`:823`) need the hardware to prove "not scanning"; a scanning display passes the arbiter only in the trial with a bound capable driver. Model `e9810_display_*()` (header `:122-146`) + host tests |
| R1-S3 should | lost display state = dead display, resume reports success, coverage too small | **choice: veto** (a daily DT never sleeps deep with the display on) + the retention trial only in the trial DTBs (`samsung,deep-display-retention-trial`); coverage 41 registers (DECON 16, fb0 window 12, IDMA 2, DSIM 7, SysMMU enables) (`decon_drv.c:3741`, compare `:3767`); resume returns -EIO on loss/no restart (`:3892`, `:3919`); `.end` latches the fault and logs `the display was NOT restored` (`exynos9810-sleep.c:1000`). The 4.9 off/on path is designed in 6.3.1 as the next stage |
| R1-S4 nit | `enable_irq_wake()` failure swallowed | propagated (suspend refused), `wake_lost` latched until an arm works (`s2mps18-acpm.c:498`), `alarm_ok` false, the RTC refuses enabled alarms (`rtc-s2mps18-acpm.c:181`, `:198`, `:222`), `irq_stats` shows it. 7 |
| R1-S5 nit | MUIC global without lifetime protection | `s9p_muic_global_lock` around the lookup and the whole read; remove clears the pointer under it before cancelling the work (`exynos9810-max77705-muic.c:192`) |
| R1-S6 nit | unhooking did not drain a running callback | `s2mps18_acpm_set_alarm_handler(NULL)` synchronizes the IRQ after clearing (`s2mps18-acpm.c:323`); the RTC unhook (devres, before the RTC data goes) uses it |
| R1-S7 nit | failed probe after IRQ setup left sources unmasked | managed teardown installed after the IRQ request, so it runs before devres frees the IRQ: disable, mask everything (`s2mps18-acpm.c:398`, `:462`) |

Host test: 102 checks, 0 failures (47 new: the display gate over every domain/GLOBAL_CONTROL/driver
state/trial combination, late checks, the veto wiring); mutations caught: arbiter accepting an
unbound driver (2 failures), late check trusting anything (2), scanning without EN_F (3).

r1 commits: ba59a592f (R1-S1), c11908825 (R1-S2/S3), cb592641a (R1-S4/S6/S7), 87c19c972 (R1-S5),
89500d41f (doc), then this artifacts update. Build: full Image 0 new warnings, re-make compiles
nothing; W=1 (forced) 0 warnings on every r1-changed object. Image
`b3ce8d6bd391defc11c1eb96269c84167b522260ef3d151b4145650ccd637fa8` (KO `/mnt/ssd/sleep/ko-r1`,
config unchanged dcceff37). DTBs: sleep1 `6f3c000d51bbe5abb77c5cee74fc8dfa32d028d1bae6ab83b013d92aa1f750c1`,
sleep1-rtc `f9c74d5c04ef189331fa0005b4a30cbf36e0ad128b169672ac7348e166668bdd` (delta vs r0: the sleep
node's `decon` reg, `samsung,dpu-pmu-status`, `samsung,deep-display-retention-trial`).

| Pack (built at 89500d41f, `/mnt/ssd/sleep/pack-sleep1-r1.sh`) | recovery.img | manifest.json | PC copy |
|---|---|---|---|
| gekko `rom-ram/pack-romram-sleep1-r1` | `ea9ea5ff0e09b9b09d4e3352bc8adb97c7b044585dd87b9a1e0b75a5a2c894fb` | `06727965...` | `C:\Users\Patrick\tools\trial-romram-20261104\sleep1-r1\` |
| gekko `rom-ram/pack-romram-sleep1-rtc-r1` (**S-RTC**) | `c4de0126c0ac3414c8ba4522339fb7c801e889d9e0f22dea7e8c569ca4f4addd` | `eee55ac5...` | `...\sleep1-rtc-r1\` |

The r0 images on the PC (`sleep1\recovery.img`, `sleep1-rtc\recovery.img`) were deleted after the
r1 copies verified; their manifests, SHA256SUMS and PROVENANCE stay.

## 16. Sol R2 (on c47efde70) and r2
R1-S1, S2, S3, S5, S6, S7 resolved; host test 102/0; the policy (refuse sleep while an accepted
wake alarm cannot be delivered) agreed. Two items:

| # | Finding | r2 change |
|---|---|---|
| R2-S1 (R1-S4) | `wake_lost` refused the enabled alarm that alarmtimer_suspend() programs before the PMIC suspend callback could retry the arm: a transient failure blocked its own recovery | balanced retry before accepting an enabled alarm: `s2mps18_acpm_wake_recover()` (`s2mps18-acpm.c:491`: enable_irq_wake, then disable_irq_wake at `:504`, clears `wake_lost` on success), called from the RTC alarm check (`rtc-s2mps18-acpm.c:188`); `wake_mutex` (`s2mps18-acpm.h:90`, init `s2mps18-acpm.c:771`) serializes it with suspend (`:525`) and resume (`:554`). Section 7 |
| R2-S8 (doc) | G12 said G3D needs no work, but the bound Mali platform vetoes every system suspend (`mali_exynos9810_platform.c:67-74`) | G12, section 1 (new "pre" stage), 6.4 and 11 corrected: the GPU system-sleep fix (`crownlte-gpu-pm-1`, in progress) is a prerequisite for T1-T3; no GPU code here |

## 17. deep-b: r16 refusal, the cancel path and the thaw lines (2026-11-26)

r16 step 2 (`int16-sleepu-r16-run-20261125-190019`): `deep refused: cal_pm_enter(8) -5 (GRP2 en=0xff
INFORM0=0x4 0x610=0xd00f6e7e): undone`, `PM: System core suspend callback ... failed.`,
`Enabling non-boot CPUs ...` was the last line; the kept-armed 60 s CL0 watchdog reset the phone.

- **The -5 was this driver's read back.** `cal_pm_enter(8)` returned 0; the check compared INFORM0
  with a fixed 0x8 (the mode number). The CAL writes `CPU_INFORM_SLEEP` = 4
  (`flexpmu_cal_define_exynos9810.h`), as S0/S1c hardware read. GRP2 en=0xff has CPU0's bit and
  0x610 differs only in read-only bit 12: every armed entry was refused. The check now uses
  `CPU_INFORM_SLEEP` (`e9810_cal_bad_readback()`).
- **The undo.** r16 armed SYS_SLEEP in syscore suspend and, on the refusal, replayed
  `cal_pm_earlywakeup()` there with no firmware call, then failed syscore suspend. deep-b arms in
  `.enter` after every other check (5.1 step 6), so a refusal before the entry writes nothing, and
  a cancel after it resets only CPU0's hand-off (5.1 step 6a). `cal_pm_exit()` /
  `cal_pm_earlywakeup()` run only after an SMC. (4.9 also runs them with no firmware call when a
  wakeup skips `.enter`, section 2.5; deep-b has nothing armed then.) A CAL save that is not
  restored no longer leaves stale conditional entries (`pmucal_rae_save_seq()` clears
  `need_restore`).
- **Log rule.** The thaw lines and the PSCI CPU_ON lines print for every deep cycle that is not a
  clean sleep (refused, cancelled, aborted, early return, CAL exit or CPU0 reset failed) and for
  every cycle while a trial plan runs (since fix2 not after the plan is done; the last step's own
  cycle is still covered); a clean sleep logs them when the cycle log limit allowed its
  `deep: CPU_SUSPEND` line (`e9810_thaw_log_always()`). They are on from `.prepare` of a deep
  cycle, decided in syscore resume and off at `.wake`/`.end`, so CPUs that come back without
  syscore resume (refused syscore suspend, failed CPU disable) are logged. Nothing prints from a
  CPU that is not online: the STARTING hook only records CNTPCT on entry and return.
- **New lines** (`sleep:` prefix unless noted; values hex):

| Line | Where, when |
|---|---|
| `deep refused: cal_pm_enter(8) ret=R readback failures=B: GRP2 en/pend=E/P EVENT_INT_EN_GRP2=V INFORM0=I (want 0x4) 0x610=M (want 0xd00f7e7e)` | `.enter`, a refused entry; B: 0x1 GRP2 enable, 0x2 INFORM, 0x4 0x610; read before the cancel |
| `deep undo: cancel SYS_SLEEP before CPU_SUSPEND (<why>): INFORM0=I GRP2 en/pend=E/P EVENT_INT_EN_GRP2=V 0x610=M; disarming CPU0` | before the reset; why = `cal-enter`, `wakeup pending`, `no firmware call` |
| `deep undo: disarm (<when>) ret=R tries=T INFORM0=I GRP2 en/pend=E/P EVENT_INT_EN_GRP2=V[; NOT DISARMED: fault latched, deep idle off (WFI only) for this boot]` | after CPU0's reset and read back (fix2 format, section 18); when = `cancel` (always), `resume` / `early return` (only if not clean) |
| `thaw: cpuN CPU_ON next (phy P[, cluster empty]): cfg=C status=S INFORM=I; cpu0 INFORM=I0; GRP2 en/pend=E/P EVENT_INT_EN_GRP2=V` | control CPU, BP prepare, before the PSCI CPU_ON (more hotplug work runs in between) |
| `psci: CPUN CPU_ON call` | `arch/arm64/kernel/psci.c`, right before the SMC, logged cycles only (fix2) |
| `psci: CPUN CPU_ON returned E` | `arch/arm64/kernel/psci.c`, after the SMC, logged cycles only |
| `thaw: cpuN online: STARTING CAL ret R (entered +A us, returned +B us after CPU_ON next), now +C us; INFORM=I GRP2 en/pend=E/P EVENT_INT_EN_GRP2=V` | on cpuN, AP_ONLINE_DYN |
| `thaw: cpuN NOT online: STARTING not reached; status=S INFORM=I` / `... STARTING entered +A us after CPU_ON next, CAL hooks did not return; ...` / `... STARTING CAL ret R (returned +B us after CPU_ON next); ...` / `... no bring-up reached its CPU_ON prepare; ...` | `.wake`, always (a CPU online at `.prepare` that is not online); only if the control CPU reaches `.wake` |
| `thaw: done, N of 8 CPUs online` / `... online: INCOMPLETE (missing M): fault cpu-not-back, no further deep sleep this boot` | `.wake`, logged cycles / always with a missing CPU (fix2) |

  Existing: `deep undo: no CPU_SUSPEND, syscore resume complete` (fix2 adds `(.enter <why>)`),
  `deep undo: CPU_SUSPEND returned E, running CAL earlywakeup`, `deep undo: CAL earlywakeup=R
  CPU0 reset=R`. The core prints `Enabling non-boot CPUs ...`, `CPUn: Booted secondary processor
  ...` and `CPUn is up` around them. A hang after `CPU_ON call` with no `CPU_ON returned` is in the
  EL3 call (F11); after `CPU_ON returned 0` with no `online` line, in the secondary's boot (F12).
- **Host test** (`e9810-sleep-test.sh`): the pure rule over every plan/refusal/sleep/CAL
  combination; `e9810-sleep-undo-test.c` runs the driver's real arm, cancel, `.enter`, syscore
  resume, hotplug and `.wake` functions and arm64 `cpu_psci_cpu_boot()` against mocks: the r16
  read back, the cancel lines' before/after values, which thaw lines print per cycle kind, no
  printk from STARTING, and the NOT online records.

## 18. deep-b fix2: Sol R1 on 6e2afbae9

| # | Finding | Change |
|---|---|---|
| 1 MED | a counter-only wakeup after syscore suspend skips `.enter` and is consumed by the core's `pm_wakeup_pending()`; the resume re-asked it and called the cycle `later-syscore-failed` (backoff for ordinary wakeups) | the core records what it did (`suspend_syscore_step()`, `kernel/power/suspend.c`, 6.1); syscore resume classifies from that (`e9810_enter_skipped()`): wakeup or pm_test neutral, still-suspending (error path of `syscore_suspend()`) = refusal. No second `pm_wakeup_pending()` |
| 2 HIGH | arming could forward a stale CPU0 GRP2 event before the read back; a cancel that saw a failed disarm still thawed and resumed idle with the hand-off possibly armed | stale CPU0 pending cleared before `cal_pm_enter()` (refusal, nothing armed, if it stays); `e9s_cpu0_disarm()` on every cancel and after every firmware return: core-on sequence, read back (`e9810_cpu0_armed()`), one retry after an explicit pending clear, then fault `cpu0-disarm` + deep idle off (WFI only, `exynos9810_cpuidle_disable_deep()`) for the boot |
| 3 MED | a secondary left off by CPU_ON still let the cycle count as slept | `.wake` compares with the CPUs online at `.prepare`: fault `cpu-not-back`, `INCOMPLETE` line, outcome `E9810_OUT_THAW_FAULT` (`e9810_cycle_outcome()`; never slept, backoff untouched), sysfs `thaw_faults`, trial plan `thaw-fault+N` and FAIL `cpu-not-back` |
| 4 MED | `CPU_ON next` precedes more hotplug work, so a missing return line did not pinpoint EL3 | `psci: CPUN CPU_ON call` right before the SMC (same flag as the result line); F11/F12 reworded, F13 added: a NOT online line needs the control CPU to reach `.wake` |
| 5 MED | new interrupts-off printks could flush a stalled legacy console (Samsung UART TX poll) | no printk in syscore suspend/resume or `.enter`: their lines (refusals, cancel, disarm, stale event, `deep: CPU_SUSPEND`, undo, wakeup bits, watchdog routing) are formatted into a 16-line buffer and printed from process context at the first thaw BP prepare (before the first CPU_ON), else `.wake`, else `.end`; overflow says how many were dropped |
| R1 note | the trial logging override keyed off `plan_n` and stayed on after the plan | `e9s_plan_running()` (active and not done) |

**Breadcrumbs that survive a reset** (pstore console ring, `no_console_suspend` trial DTBs; there
is no serial console in these DTBs, the ring is the only console): every line printed in process
context, i.e. `.prepare` refusals, the core's CPU freeze lines, then after the return the buffered
syscore/`.enter` lines (printed before the first CPU_ON), every `thaw:` and `psci: CPU_ON` line,
`.wake` and `.end`. Lost on a reset: buffered lines of a cycle that hangs between the CPU freeze
and the first CPU_ON (F4/F5); the trace then ends at the freeze. The thaw lines, the most useful
for the r16 class of hang, are written synchronously before and after each CPU_ON.

**Host tests**: `e9810-sleep-test.c` adds the outcome ladder over every refusal/sleep/SMC/missing
combination, the backoff and veto after a thaw fault, the skipped-`.enter` rule and the armed
predicate (691 checks). `e9810-sleep-undo-test.c` adds the exact R1-1 sequence (a counter-only
wakeup consumed by the core's check, resume asks nothing), later-syscore failure and pm_test, the
stale CPU0 event (cleared / stuck), the disarm retry and last resort on cancel, resume and early
return, a failing core-on sequence, CPUs not back (no STARTING, rejected CPU_ON for all, no
prepare, STARTING without online), `CPU_ON call` as the last line before each SMC, no printk from
the interrupts-off functions and the buffered lines before the first CPU_ON, the note overflow,
and the plan override ending (25 undo + 21 thaw-log scenarios). The script also fails on any
printk in those functions. `sleepu-plan-test.py`: thaw-fault verdicts and step (27 mutants).

## 19. r17: the deep resume hang, and the trial sleep watch (2026-11-26)

r17 (`int16-sleepu-r17-run-20261125-214504`, deep-b f3eb3d09c): step 1 (s2idle 15 s) PASS; step 2
`deep request: deep allowed`, `PM: suspend entry (deep)` at 216.406 s, USB gone, dark for ~1 h, no
reset, a short power press did nothing, forced restart. The pstore console ring (read by 4.9 as
`pmsg-ramoops-0`) holds only the last 16 KB: from 3748 s to 3940 s a soft lockup report every
24.000 s, `CPU#0 stuck for 3311s..3468s! [kworker/u32:15:4141]`, `Workqueue: async
async_run_entry_fn`, `pc : schedule_timeout+0xf8`, `lr : schedule_timeout+0x3c`, trace
`schedule_timeout <- wait_for_common <- wait_for_completion <- dpm_wait <- dpm_wait_for_superior <-
device_resume <- async_resume`, pstate 0x00400005 (EL1h, DAIF clear), taint `S L` only (no `W`).
The `dmesg-ramoops-0.enc.z` record next to it is stale: an older 6.12 panic ("Panic#2",
audio selftest, partly garbled); r17 itself never panicked.

### 19.1 What the trace says

- **The task is not sleeping.** In the r17 vmlinux (`ko-sleepu-r17`), `schedule_timeout+0x38` is
  the `bl schedule` of the `MAX_SCHEDULE_TIMEOUT` path, `+0x3c` its return (= lr), and `+0xf8`
  (0xffff800080f57d88) the `cmp x8, x9` of the stack-protector check on the way out, right after
  `ldur x9, [x29, #-8]`. So `schedule()` had returned (the kworker had been woken: its parent or
  supplier had completed) and the CPU never executed the next instruction again: 8 of 8 reports
  over 192 s have the same pc and registers.
- **CPU0's stopper never ran after the resume.** `stuck for` is `now - watchdog_touch_ts` in 2^30 ns
  units: 3512 - 3311 = 3669 - 3468 = 201, i.e. the last `softlockup_fn()` on CPU0 ran between
  215.8 s and 216.9 s of `sched_clock`, which stands still across the sleep: at the deep entry.
- **But CPU0's hrtimers ran on time** (every report at x.0238 s, 24.000 s apart), with
  `get_irq_regs()` = the kworker's frame, and no hard lockup (the buddy detector counts hrtimer
  interrupts, `kernel/watchdog.c:688`), no RCU stall (PREEMPT_RCU takes the tick that interrupts
  preemptible task context as a quiescent state, `kernel/rcu/tree_plugin.h:818-828`).
- **This is the GIC-400 handler loop.** `gic_handle_irq()` (`drivers/irqchip/irq-gic.c:335`) reads
  GICC_IAR in a `do { } while (1)` until no interrupt is pending. If one interrupt is pending
  again as soon as it is EOId, CPU0 never leaves that one exception: every other interrupt,
  the arch timer PPI included, is dispatched from inside the loop with the original frame
  (hence the fixed pc and on-time reports), but `irq_exit_rcu()` (softirqs) and
  `arm64_preempt_schedule_irq()` are never reached, so the stopper (and everything else bound to
  CPU0: its per-CPU kworkers, ksoftirqd/0, timer softirq, the IRQ threads of SPIs routed to CPU0)
  never runs. A plain sleep in `wait_for_completion()` would show `swapper/0` in `cpu_do_idle`, a
  real lockup with interrupts off would trip the buddy detector. A storm through the normal IRQ
  exit would have let the stopper preempt (full preemption, `Dynamic Preempt: full`).
- **Why it never ends.** The kworker is current on CPU0 and cannot migrate; `dpm_resume()` waits
  for it in `async_synchronize_full()` (`drivers/base/power/main.c:1154`), so the resume never
  completes, user space is never thawed (no display, no USB, the power key is handled in hardirq
  but nothing consumes it). The interrupt was not caught by the spurious-IRQ detector, so it is not
  a plain handler returning IRQ_NONE nor a non-oneshot threaded IRQ (both are disabled after 100 000
  unhandled), but a chained parent (no `note_interrupt()`), a per-CPU PPI, or a handler that returns
  IRQ_HANDLED without clearing its source.
- **Why the CL0 watchdog did not reset.** It was armed (kept armed through deep, 60 s) and it kept
  being petted: `WDOG_HW_RUNNING` makes the watchdog core ping from its hrtimer and its `watchdogd`
  kthread worker (not freezable, not bound to CPU0) until user space opens it
  (`s3c2410_wdt.c:1607-1615`, "kernel pings until userspace opens it"). The kernel was alive on
  CPUs 1-7, so the pings never stopped. Neither its resume nor a missed restart is involved. (So
  at least one secondary CPU was back online and scheduling: the thaw had worked.)
- **Why no DPM watchdog would have helped.** `dpm_watchdog_set()` runs after
  `dpm_wait_for_superior()` (`main.c:1037-1040`): a wait for a parent is never covered (and the
  option is off in the config anyway).

### 19.2 Ranked hypotheses for the interrupt (not decided by r17)

1. (mechanism, near certain) CPU0 livelocked in `gic_handle_irq()` by one interrupt that re-pends
   at once, starting within microseconds of the kworker getting CPU0 back after its superior's
   resume completed: a deep-only interrupt source whose state was lost in SYS_SLEEP and that the
   superior's resume just re-enabled, or whose clearing needs the child's resume, which can no
   longer run.
2. (source, most likely) an interrupt that bypasses spurious detection: the pinctrl EINT paths:
   `exynos_eint_gpio_irq()` returns IRQ_HANDLED when SVC reads no group
   (`drivers/pinctrl/samsung/pinctrl-exynos.c:359`; GPIO EINT blocks outside ALIVE lose their EINT
   state in SYS_SLEEP), and the chained wakeup EINT parents (`exynos_irq_eint0_15`,
   `exynos_irq_demux_eint16_31`) for the gpa0-gpa3 wake pins (PMIC gpa0-1 level-low after an RTC
   wake, power key gpa2-4) whose filter/mask the deep path switches (S3).
3. a deep-only power-cycled IP with a level interrupt and a handler that acks without clearing:
   PCIe RC0 / DHD host-wake (RC power-off in suspend-noirq, on in resume-noirq), UFS (link off,
   full init), USB/dwc3, DPU (retention trial).
4. a per-CPU PPI (no spurious detection at all). Unlikely: CPU0's own timer PPI works.

The ACPM mailbox is not a candidate: it is a ONESHOT threaded IRQ (masked until its thread runs).
No device name can be recovered from r17 (the kworker's device and its superior are only pointers
in the register dump). **No fix without that evidence** (deliverable 3): the next run names the
interrupt.

**What the next run must capture**: the sleep watch report (19.3) from `pmsg-ramoops-0` and the
panic record `dmesg-ramoops-0.enc.z` (raw deflate: `zlib.decompressobj(-15)`; check that it says
`sleep watch:` and not the stale "Panic#2"). Deciding lines: `cpu0: ... GICC HPPIR <INTID>` (the
interrupt pending inside the loop) with `IRQs since dpm_prepare:` (its rate, or its child's), and
`GIC SPIs pending and enabled: ... <INTID>(irq <n> <name>)-><targets>`; plus the last
`deep cycle N: <phase>` line and the slow/done callbacks (where the resume was). HPPIR of a pinctrl
EINT SPI -> 2; PCIe/UFS/USB/DPU -> 3; < 32 -> 4; HPPIR 1023 with cpu0 in a normal context -> not a
storm (look at `in flight:`).

### 19.3 The trial sleep watch (`drivers/soc/samsung/exynos9810-sleep-watch.c`, TRIAL ONLY)

Bound only by `exynos9810-crownlte-trial-sleep-watch.dtsi` (included last by the sleepu trial DTS,
after the fw-path dtsi whose bootargs it replaces). Built with `CONFIG_EXYNOS9810_SLEEP`; no
Kconfig or config change.

- **Cycle watchdog**: an hrtimer, `CLOCK_MONOTONIC` (stands still while asleep, s2idle and deep),
  `HRTIMER_MODE_REL_HARD`, armed at the start of `dpm_prepare` and cancelled at the end of
  `dpm_complete` (PM core `suspend_resume` tracepoint): the awake time of one cycle, budget
  `samsung,cycle-budget-ms = <15000>`. Hard-IRQ, so it fires on a CPU livelocked in the GIC loop.
  On expiry: stall report; 300 ms later (every CPU has answered its report IPI; a cycle that
  finishes meanwhile is left alone) `s3c2410wdt_crownlte_stop_petting_rearm()` and `panic()`.
- **CL0 final stop for the panic**: the existing final stop (`s3c2410wdt_crownlte_stop_petting()`),
  plus, new in `s3c2410_wdt.c`, a re-arm when s2idle had switched the counter off
  (`pm_stopped`): PMU routing on, the saved WTCON with the reset enabled, WTCNT = the saved WTDAT
  (one full 30 s timeout, so the pstore dump is written first). Deep keeps the counter armed
  anyway (60 s while suspended, 30 s after its resume).
- **softlockup_panic=1** (trial bootargs): the backstop for a CPU that stops scheduling outside a
  cycle; in a stuck cycle the 15 s budget fires first (the soft lockup report comes 20-24 s after
  the CPU's last schedule).
- **Progress, deep cycles only**: a line per device phase start, a line per callback on the way
  back that took >= 2 ms or failed (at most 24 per cycle, the rest counted), a summary at the end.
  Callback times come from the `device_pm_callback_start/end` tracepoints (all phases, a 32-entry
  ring of the last completed ones and a table of those in flight).
- **ramoops**: not enlarged. The 32 KiB at 0xfed10000 is exactly 4.9's `exynos_ss` `log_pstore`;
  4.9's `log_cachedump`/`log_etm` precede it and its `log_kevents` (written by the running 4.9)
  follows at 0xfed18000, and 4.9 parses exactly a 16 KiB dmesg record + 16 KiB (its pmsg = our
  console). The split stays. A panic stores the last ~27 KB of dmesg in the 16 KiB record (deflate,
  buffer = record * 100 / 60, `fs/pstore/platform.c:227`; ramoops keeps only Part1, `ram.c:364`).

**Timeline** (superseded by 19.4: the `panic=30` restart of the watch's panic is now a checked
SWRESET, and a SWRESET with the normal INFORM pair returns to Lineage as well as a watchdog reset;
the CL0 reset is the 60 s backstop) of a stall like r17's: stall at T (resume, ~0.5 s after
dpm_prepare's awake time) ->
report at <= 15 s of awake time -> +0.3 s CL0 final stop + panic, dmesg record written -> `panic=30`
restart at +30 s refused by the restart guard (`exynos9810-diagnostic-restart`), CPU spins -> CL0
reset at +30 s (60 s if the watchdog's own resume had not run yet in a deep cycle) after the final
stop -> shim bounce -> Lineage (adb, then pstore). About 1-1.5 min from the stall to the reset,
instead of a dark phone until the owner wakes.

**New lines** (`sleep watch:` prefix; trial DTB only):

| Line | When |
|---|---|
| `TRIAL ONLY: every system sleep cycle must finish within 15000 ms ...` | probe (dev_warn) |
| `deep cycle N: <phase>` | deep cycles, each device phase start (prepare ... complete) |
| `<phase> <driver> <device>: <us> us[ FAILED]` | deep cycles, a callback on the way back >= 2 ms or failed, <= 24 per cycle |
| `deep cycle N: <ms> ms awake (budget 15000 ms)[, STALL REPORTED then completed]; callbacks prepare .. suspend .. late .. noirq ..; back: noirq n (ms) early n (ms) resume n (ms) complete n; failed n; slow lines n (+n not printed); untracked n` | end of dpm_complete of a deep cycle |
| `s2idle cycle N: <ms> ms awake (budget ...)[, STALL REPORTED then completed]` | s2idle cycle over half the budget |
| `TRIAL ONLY: <deep/s2idle> cycle N STUCK: <ms> ms awake since dpm_prepare (budget ...); phase <p> <started/ended> <ms> ms ago; report, then ...` | expiry, stage 1 |
| `cpuN: <comm>:<pid> interrupted at <pc symbol>; GICC HPPIR <id> RPR <p>; SGI/PPI pending <x> active <x>; IRQs since dpm_prepare: <irq>(hw <h> <name>)+<count> ...` | stage 1, from each online CPU |
| `GIC SPIs pending and enabled: <n>: <INTID>(irq <virq> <name>)-><targets> ...` / `GIC SPIs active: ...` | stage 1 |
| `in flight: <phase> <driver> <device> on <comm>:<pid> (cpuN), <ms> ms` + its stack | stage 2 |
| `N device PM callbacks in flight (n not tracked), n completed this cycle (failed n)` / `done: <phase> <driver> <device> <us> us` | stage 2 |
| `cpuN: no answer to the report IPI in 300 ms (interrupts off?)` | stage 2 |
| `CL0 watchdog: reset due within <s> s ...` / `CL0 watchdog NOT running with its reset (<err>) ...` | stage 2 |
| `s3c2410-wdt: sleep watch: counter was off for system suspend, re-armed with its reset: ...` | stage 2, s2idle stop only |
| `Kernel panic - not syncing: sleep watch: <mode> cycle N stuck in <phase> (TRIAL ONLY)` | stage 2 |

**Residual gaps**: a hang after `dpm_complete` with every CPU scheduling (thaw, user space) is not
caught (no hung-task detector in the config); a hang inside the s2idle loop with the tick frozen
looks like a sleep (nothing runs); a hang with only CPU0 online and interrupts off is the CL0
watchdog's (as r16).

**Host test** `tools/testing/crownlte/e9810-sleep-watch-test.sh`: the pure block of
`include/soc/samsung/exynos9810-sleep-watch.h` (`-Wall -Wextra -Werror`): every
`trace_suspend_resume()` action in the tree (dpm_* = a phase with one start and one end site, all
others ignored), progress-line rule over every mode/phase/time/error/count, budget bounds and the
trial budget against the soft lockup panic, top-N against a reference on 20 000 random sets, GIC
helpers (65 672 checks); structure: no sleeping call or non-raw lock in the probes and hard-IRQ
paths, the NONE check before arming, stage 2 order (report, final stop, panic), hard-IRQ
monotonic timer, trial bootargs = fw-path bootargs + `softlockup_panic=1`, only sleepu DTS files
include the dtsi, after the fw-path dtsi. 25 mutants: 24 killed, 1 equivalent (the zero-count
guard of `e9sw_top_add()`).

**Build** (branch resume-a, 44dee2b44, out dir `/mnt/ssd/r13-sol-out`, config unchanged
crownlte-int14.config 31502178): Image b4b08f9f0ef753ce047131c69fc901d2db7560b0961c1bb48eee86dbe15a60eb
(33742856 bytes, the r17 size: loader layout unchanged), vmlinux
e0db99f0bf41a36d29893f0df4928613c1cf99e493429dafb127b9f1de4d6a05, System.map
56b09ee37d977f7540fcbbf7576e423759385b139964dd0b40b08f7270c36df1; trial DTB
`exynos9810-crownlte-romram-v23a-int16-sleepu.dtb`
213eef8474026973c277d00bb640085fe1292b6a3c7ccdc9ceb0a8cf66e99978 (61704 bytes; r16/r17 b54d20fe,
which the same build-dtb.sh reproduces from f3eb3d09c; the decompiled diff is the bootargs and the
new node only). W=1 clean for the touched objects. Build-only, not run.

### 19.4 Follow-up before r18: a proven CL0 reset and a second route (2026-11-26)

Two independent answers to r17 were judged blind; this branch (resume-a) was chosen, and the other
(resume-b 4aee75cdd) contributed its panic SWRESET route. This follow-up makes the self-recovery
of 19.3 hold without assuming that the CL0 watchdog survives a sleep cycle.

**Correction to 19.3 and to 6f3e5f02e's message**: a watchdog reset is not the only way back.
The shim publishes the normal INFORM2/INFORM3 pair (0x12345678/0x12345670) at boot; any reset that
finds it, a PMU SWRESET as much as a watchdog reset, boots normally and the shim returns to
Lineage (the G-POWEROFF and emergency-restart paths already rely on that).

- **CL0 final stop, proven** (`s3c2410wdt_crownlte_stop_petting_rearm(why, &proof)`,
  `s3c2410_wdt.c`). Under `wdt->lock`, taken by a trylock bounded at 100 ms (the caller can be the
  panic CPU with the others stopped, as in `s3c2410wdt_restart_guarded()`):
  1. a running counter first gets the 60 s backstop timeout (`S3C2410_WDT_BACKSTOP_TIMEOUT` =
     `S3C2410_WDT_SUSPEND_TIMEOUT`, precomputed at probe since `clk_get_rate()` may sleep), no
     reload, only while reloading is still allowed and no deadline is installed; the final stop's
     one last reload then loads it. So the `panic=30` restart (below) comes first and the CL0
     reset is the backstop;
  2. the final stop, latched for good;
  3. PMU reset routing on (0x408 AUTOMATIC_WDT_RESET_DISABLE and 0x40c MASK_WDT_RESET_REQUEST,
     bit 24), whatever set it: unmasking never delays a reset;
  4. a counter that is off or has its reset disabled is switched on with the backstop count:
     stopped by an s2idle suspend (`pm_stopped`, from the saved WTCON), **lost in a kept-armed deep
     sleep whose resume has not run** (the block was reset in SYS_SLEEP: from the WTCON recorded by
     the kept-armed setup, `wtcon_armed`), or off for any other reason (WTCON as found). The saved
     WTCON/WTDAT get what was written, so a resume that still runs re-arms (without a reload) the
     same way (a kept-armed resume still returns to the faster run-time prescaler, which can only
     bring the CL0 reset forward).

  Then, outside the lock, the **proof**: PMU 0x408/0x40c read back with bit 24 clear, WTCON enable
  and reset set, and **WTCNT read twice** (polled every 20 us for up to 50 ms; one tick is ~0.9 ms
  at the 60 s count): only a counter that goes down will expire, WTCON alone does not show a gated
  counter clock. `crownlte_wdt_proof_faults()` (pure, `crownlte-wdt.h`) names what failed; the
  call returns the timeout only if nothing did, else -EIO.
- **Suspend cannot undo it** (item 1a). `s3c2410wdt_suspend()` now sets the PMU reset mask inside
  the same `wdt->lock` section as its check, save and stop (the syscon regmap is spinlock based);
  before, the mask came after the unlock, so a re-arm on another CPU between the two had its reset
  masked again. A re-arm now runs either before the section (counter running and no longer petted:
  the suspend is refused, nothing masked) or after it (it unmasks and switches on). The kept-armed
  path records `wtcon_armed`/`suspended_armed` under the lock too, and resume reads and clears
  `suspended_armed` under it.
- **Second reset route** (item 2), `exynos9810-diagnostic-restart.c`: resume-b's checked panic
  SWRESET, narrowed to **the sleep watch's own stall panic**. Stage 2 stores `panic CPU + 1` right
  before its `panic()`; the guard takes the exception only if all hold: DT
  `samsung,sleep-watch-panic-reset` (trial-sleep-watch.dtsi only) with
  `CONFIG_EXYNOS9810_DIAGNOSTIC_ORIGINAL_RESET` (=y in crownlte-int14.config), no restart command
  (`emergency_restart()` from `panic()`), the guard runs on `panic_cpu`, and
  `exynos9810_sleep_watch_panicked(panic_cpu)`. Then CAL initialised, the probe's chip revision,
  normal INFORM2/INFORM3 (read only, never written), the DFD preparation, INFORM re-checked;
  0x41c (CPU reset disable from SWRESET) logged; no ACPM STOP (it can sleep; best effort under
  the original policy anyway); SWRESET, 1 s, and if the SoC is still running the restart spins
  and the CL0 backstop resets. Every other panic restart is refused as before.
- **Why it does not conflict with panic-a-opus** (`panic-restart-design-r8.md`). That design
  makes *any* panic reset, armed per boot by the harness with a token (`diag_route`, a panic
  notifier that sets `panic_timeout = 1`, `CONFIG_CROWNLTE_TRIAL_PANIC_RESET`), and its guard
  branch halts every panic that is not FIRING. This exception is not armed by anyone: it exists
  only in the sleepu trial DTB (the same trial-only gate as the watch itself), it covers one panic
  whose cause the kernel raised itself, it keeps `panic=30`, writes no state the design reads
  (no `diag_route`, no `panic_timeout`, no INFORM write) and adds no new boot-slot exposure (the
  CL0 reset it runs ahead of boots the same normal INFORM). If both land, the exception goes into
  that panic-CPU branch next to the FIRING test (`FIRING -> diag_panic_reset(); else if the
  watch's panic -> this; else halt`); both end in the same single SWRESET write with the normal
  INFORM pair. The DFD preparation here is the ordinary guard's (it writes only with the DFD
  dump armed, 0x500 bit 0, exactly as an ordinary restart does); panic-a's never-clear rule stays
  its own.
- **IRQ names in the stall report** (item 3): `e9sw_irq_name()` read `desc->action->name`
  without a lock; `__free_irq()` (kernel/irq/manage.c) unlinks the action under `desc->lock`, and
  after `free_irq()` returns the driver may free the name. It now takes `desc->lock` by a bounded
  raw trylock with IRQs off (1 ms; `(busy)` if not free), copies the action or chip name into a
  caller buffer under it, inside `rcu_read_lock()` (descriptors are freed after a grace period).
  Hard-IRQ safe: the IPI and hrtimer paths never hold a `desc->lock`.
- **The s2idle stall path** (item 4): **the re-arm happens**, the window alone does not cover it.
  A soft lockup counts from the CPU's last schedule, which can precede `dpm_prepare`, so
  `softlockup_panic` can fire inside a cycle before the 15 s budget; after `panic()` the CPU spins
  with IRQs off and the watch's hrtimer never runs. A panic notifier (priority `INT_MAX - 1`, on
  the panic CPU before `kmsg_dump`) does the same proven final stop for any panic while a cycle is
  armed (`dpm_prepare` start to `dpm_complete` end, which brackets the watchdog's own suspend and
  resume, so `pm_stopped` is only ever set inside it), unless stage 2 already did. Its restart is
  refused (not the watch's panic), and the CL0 backstop resets at 60 s.

**Timeline** (replaces 19.3's): stall at T -> report at <= 15 s of awake time -> +0.3 s proven CL0
final stop (60 s backstop count) and its report, then `panic()`, dmesg record written -> +30 s
`panic=30`: the guard's checked SWRESET -> normal boot -> shim -> Lineage. If the SWRESET is
refused or does not reset: CL0 reset 60 s after the final stop -> Lineage. Another panic inside a
cycle: notifier final stop -> refused restart at +30 s -> CL0 reset at +60 s -> Lineage. About
30 s (60 s at worst) from the report to the reset, 45-75 s from a stall at the start of a resume.

**New and changed lines** (`sleep watch:` prefix unless noted):

| Line | When |
|---|---|
| `s3c2410-wdt: <why>: petting stopped for good (one last reload \| no reload, first stop: <who>)[, timeout raised for the panic restart][; counter <stopped for s2idle \| lost in a kept-armed (deep) sleep \| off>: switched on with a fresh count][; PMU routing write FAILED][; lock not taken in 100 ms]` | every proven final stop |
| `CL0 watchdog: PMU 0x408 <x> 0x40c <x> (bit 0x1000000)[ UNREADABLE]; WTCON <x>; WTCNT <a> -> <b> in <us> us[; re-armed: <why>]` | stage 2, panic notifier |
| `CL0 watchdog: reset PROVEN, due within <s> s (the backstop: ...)` / `CL0 watchdog: reset NOT proven (<err>, faults <x>: PMU-unreadable PMU-disabled PMU-masked off no-reset not-counting): only the panic=30 restart's checked SWRESET can reset` | same |
| `panic inside <deep/s2idle> cycle N (phase <p>): CL0 watchdog final stop` | panic notifier |
| `Sleep watch panic: checked PMU SWRESET on CPU<n> (INFORM2 .. INFORM3 ..: normal boot ...; 0x41c <x>; ACPM STOP skipped)` / `Sleep watch panic: no SWRESET (<why>); the CL0 watchdog is the backstop` / `Sleep watch panic: SWRESET did not reset; ...` | restart guard (no prefix) |
| `TRIAL ONLY: the trial sleep watch's own panic restarts with a checked SWRESET` | guard probe (dev_warn) |

The 19.3 lines `CL0 watchdog: reset due within ...` / `CL0 watchdog NOT running ...` and
`s3c2410-wdt: sleep watch: counter was off for system suspend ...` are gone.

**Host tests**:
- `tools/testing/crownlte/crownlte-wdt-rearm-test.py` (new): the real re-arm, proof, suspend,
  kept-armed suspend and resume cut out of `s3c2410_wdt.c` against a model of the block (WTCNT
  counting at src_clk / (128 x prescaler), reset at 0 with the reset and the PMU routing on) and
  of the PMU regmap (failing or non-sticking writes, unreadable): a proven reset at 59-60.5 s from
  every starting state (run-time, s2idle-stopped incl. another count, deep kept armed retained or
  lost, lost with its PMU routing, off, reset disabled, masked by someone else); a resume after
  the re-arm keeps it; **another CPU's re-arm injected at the suspend's first PMU mask write**
  (item 1a) runs after the lock section and the reset still comes; a later suspend is refused and
  masks nothing; PMU unreadable / write failing / not sticking and a gated counter clock each
  -EIO with their fault; no slowing under a deadline or after an earlier final stop; a lock held
  by a stopped CPU waited for 100 ms; no instance; `crownlte_wdt_proof_faults()` against a
  reference on 200 000 random proofs. 200 117 checks; 13 mutants, 13 caught.
- `poweroff-test.py` (extended): the guard exception: SWRESET with the normal pair and no STOP;
  refused without the property, for another panic, for a watch panic won by another CPU, off the
  panic CPU, without a panic, with a command (also empty), with INFORM2 or INFORM3 not normal
  (and not written), DFD stuck, CAL down, revision changed, no context; ordinary prepared and
  emergency restarts still reset, an ordinary panic restart is still refused; gating on the
  property and the original policy checked in the source. 653/655 checks (ORIG=1/0); 30 mutants
  (8 new), 30 caught.
- `e9810-sleep-watch-test.sh` (extended): stage 2 order (report, proven final stop, its report,
  the guard flag, panic), the flag written only there, the IRQ name read only between the
  `desc->lock` trylock and unlock, copied, bounded, under RCU, no other irqaction read; the panic
  notifier gated on an armed cycle and the watch's own panic, registered, never stopping the
  chain; the guard exception tied to the watch's panic; `samsung,sleep-watch-panic-reset` only on
  the guard node of the trial dtsi; `panic=N` at least 15 s before the CL0 backstop. 65 672 pure
  checks; 14 ad-hoc structural mutants, 14 caught.

W=1: `s3c2410_wdt.o`, `exynos9810-sleep-watch.o`, `exynos9810-diagnostic-restart.o`: 0 warnings.
No config change (EXYNOS9810_SLEEP, DIAGNOSTIC_ORIGINAL_RESET, S3C2410_WATCHDOG already =y). DT:
the trial dtsi adds `samsung,sleep-watch-panic-reset` to `/diagnostic-restart@14060000` (the
compiled sleepu DTB differs from 213eef84 in that property only).

### 19.5 Fix round 2 (Sol review R1, 2026-11-26)

Seven findings on 19.3/19.4, all fixed before r18. Item numbers are the review's.

- **When a cycle is stuck** (item 1). 19.3 measured CLOCK_MONOTONIC from `dpm_prepare`. That is
  wrong for s2idle: `tick_freeze()` (kernel/time/tick-common.c) suspends timekeeping only once
  *every* online CPU froze, so a CPU that falls back to ordinary idle keeps CLOCK_MONOTONIC running
  while the platform legitimately waits up to 45 s for its wake alarm, and a slow but healthy
  cycle could pass 15 s too. Now (`struct e9sw_clock`, pure, `exynos9810-sleep-watch.h`):
  - only **awake time** counts: the window from `s2idle_enter()`'s `machine_suspend` start to its
    end (val `PM_SUSPEND_TO_IDLE`, interrupts on, around the `swait`) is excluded, the timer is
    cancelled for it (`hrtimer_try_to_cancel()` under the lock). A deep cycle's firmware sleep
    needs nothing: syscore suspends timekeeping around it. The deep `machine_suspend` (interrupts
    off) is still ignored;
  - **stuck** = the DT budget of awake time **without PM progress** (a device phase or a device PM
    callback starting or ending, `s2idle_enter()` returning), or **120 s awake in all**
    (`E9SW_CAP_MS`: a livelock that keeps completing callbacks). Budget range 2-60 s;
  - **confirmed before acting**: stage 2 acts only if no progress event happened since the report
    (`e9sw_still_stuck()`; the cap acts regardless), else the report is withdrawn
    (`stall report withdrawn: N PM progress events since it; watching on`) and watching goes on.
    A report followed by the cycle reaching `s2idle_enter()` is moot too.
  - **Budget: 15 s, unchanged**, now of awake time without progress. Healthy cycles r15-r17 (serial
    kmsg timestamps, which also stop in a frozen s2idle): at most **355 ms awake in all** from
    `PM: suspend entry` to `PM: suspend exit` (r17 s2idle 125.861-126.216 s; r15 112.0-112.33 s;
    r12 deep abort 0.21 s), the longest gap between PM events inside one **130 ms** (PCIe RC0
    resume-noirq power-on to link up, r17 125.958-126.088 s). 15 s is > 40x the whole cycle and
    > 100x the longest quiet gap, and stays below the soft lockup's 20 s, so in an r17-type stall
    the watch reports first (stall + 15 s, acts at + 15.3 s). No healthy deep resume exists yet
    (r17 hung in the first): a deep resume callback that legitimately runs > 15 s alone would be
    reported; nothing in the 4.9 kernel's deep resume does.
  - Timer discipline: every (re)start is an `hrtimer_start()` under `e9sw.lock`, the callback
    returns `HRTIMER_NORESTART` and leaves a timer queued by another CPU alone (no
    `hrtimer_forward`), so the s2idle and arm paths can never race the callback's restart.
- **Recovery never blocks** (item 2). The guarded watchdog maps the PMU syscon privately at probe
  (`wdt->pmu_base`, checked against the regmap's values at the routing registers before use). The
  re-arm's routing writes (`s3c2410wdt_route_direct()`, read-modify-write of bit 24 only; 0x408 and
  0x40c read 0xfeffffff on r17, the other bits are kept) and the proof's reads are direct MMIO,
  never the regmap and its lock. Without the mapping the proof fails (`PMU routing NOT MAPPED`,
  fault PMU-unreadable). `wdt->lock` stays a 100 ms bounded trylock.
- **The re-arm owns CL0, in every order** (item 3). The recovery first sets the sticky
  `wdt->rescue`, then `mb()`, then writes. Every path that writes CL0 or its routing (suspend,
  resume, start, user stop, timeout changes) checks it under `wdt->lock` before writing (refused)
  and re-checks it after its writes (`s3c2410wdt_rescue_recheck()`: `mb()`, then redo the
  recovery's re-arm, Dekker pairing with the recovery's flag-then-write). So a suspend that held the
  lock past the 100 ms bound and already passed its check (the review's case) undoes its own stop
  and mask (`suspend undone: the sleep watch's recovery took the watchdog meanwhile`, -EBUSY). The
  recovery records the tick and WTDAT it left (`rescue_wtcon/rescue_wtdat`); a racing section that
  changed them gets them restored. If the recovery ran without the lock and its proof failed, it
  waits for the lock once more and repeats (`lock not taken in 100 ms, twice`).
- **No route next to the other trial route; 0x41c checked** (item 4). The guard's exception now
  refuses unless 0x41c (CPU_RESET_DISABLE_FROM_SOFTRESET) & 0x3 is clear, read before and after the
  DFD preparation (design r8 A4.2; 4.9's default 0xfffffffc passes). And it is never set up next to
  the panic-restart route: probe refuses `samsung,sleep-watch-panic-reset` if the same node has
  panic-a's marker `samsung,trial-panic-reset` or `CONFIG_CROWNLTE_TRIAL_PANIC_RESET` is built in
  (`samsung,sleep-watch-panic-reset refused: ...`); the host test also fails any sleepu DTS whose
  includes carry the marker. The panic-a series must refuse the other way round (its
  `diag_panic_setup()`: `not ready: sleep-watch route` when `samsung,sleep-watch-panic-reset` is on
  the node). This replaces 19.4's "if both land, the exception goes next to FIRING": the two trial
  routes are exclusive, at DT and build level.
- **The exception is bound to the exact panic** (item 5). The watch's panic message carries this
  boot's random token (`sleep watch: <deep|s2idle> cycle N stuck in <phase> (TRIAL ONLY,
  <16 hex>)`). Stage 2 marks its CPU, then calls `panic("%s", msg)`; the panic notifier binds the
  guard's exception only if it runs on that CPU **and** `panic()`'s message is exactly that text
  (`e9sw_panic_binds()`); any other panic, a fatal SError on the same CPU after the marker or a
  nested panic, unbinds it. The guard tests the binding (`exynos9810_sleep_watch_panicked()`).
- **Resume keeps the backstop** (item 6). Once the recovery owns CL0, resume leaves tick, timeout
  and count alone (`resume: the sleep watch's recovery owns the watchdog: tick and timeout left as
  it set them`), every timeout change is refused, and a delayed resume racing a lockless recovery
  is undone by its re-check. The recovery loads the backstop based on the hardware (prescaler and
  WTDAT), not on a timeout a racing section may not have stored yet.
- **Report order and size** (item 7). Stage 2 is scheduled 300 ms after the *end* of the report
  (no `hrtimer_forward_now()` from a late expiry). Stage 2 does the CL0 final stop first, then
  prints (never under the raw lock) the CPUs that did not answer, at most 8 callbacks in flight,
  the last 6 completed, at most 2 task stacks. All report lines go through `e9sw_emit()`, bounded
  to 10 KiB with timestamps (stacks budgeted at 2 KiB each), so report + panic (~3 KiB) fit the
  16 KiB console and dmesg records with the CPU/GIC lines of stage 1 in them; dropped lines are
  counted (`N report lines not printed`).

**s2idle residual** (review note). CL0 is **not** armed through s2idle in the trial: the trial DT
keeps it armed for deep only (`samsung,keep-armed-in-deep-suspend`, sleep1.dtsi:139; r17 step 1
`wdt not armed 0 s`). The watch is blind inside `s2idle_enter()` by design now. So a stall inside
s2idle with every tick frozen (timekeeping suspended, no wake) is caught by nothing until a wake
event comes; with a CPU that did not freeze, softlockup_panic still runs on it. It could be armed
for the trial: the CL0 counter reaches 82 s at most (26 MHz / 128 / 256 x 65535), every s2idle
step of the trial plan has its PMIC RTC wake alarm at 15-45 s, and the kept-armed suspend count
is 60 s, so a trial-only switch extending keep-armed to s2idle would reset a stuck s2idle at 60 s.
The cost: a lost wake alarm or any longer s2idle becomes a CL0 reset (RST_STAT watchdog). Not done
in this round; it needs a lead decision.

**Timeline** (replaces 19.4's): last PM progress at T -> report at T + 15 s of awake time ->
+0.3 s after the report, if still no progress: proven CL0 final stop (60 s backstop, owned for
good), the rest of the report, `panic()` bound by its message, dmesg record -> +30 s `panic=30`:
guard's checked SWRESET (INFORM normal, 0x41c clear, DFD) -> normal boot -> shim -> Lineage. If
refused or no reset: CL0 at 60 s after the final stop -> Lineage. Another panic in a cycle:
notifier final stop -> refused restart -> CL0 at 60 s -> Lineage.

**Host tests**:
- `crownlte-wdt-rearm-test.py`: + a wedged regmap lock (fatal in the model; the re-arm passes),
  the re-arm injected while a suspend holds the lock past the bound at its PMU mask write and at
  its counter stop (undone, reset at 59-61 s), deep resume after the re-arm (block kept or lost:
  backstop kept), a delayed resume whose run-time tick write races the lockless re-arm (tick
  restored, reset at ~60 s), no WTCON write by a timeout change after it, a lost block restarted by
  start() after it, the second pass, no mapping. 200 162 checks; 21 mutants, 21 caught (8 new).
  The file was committed with CRLF line ends; now LF.
- `e9810-sleep-watch-test.sh/.c`: the stall rules on simulated cycles (A healthy 45 s s2idle wait
  with CLOCK_MONOTONIC running, B 24 s of 400 ms callbacks, C a stuck callback: acts at +15.3 s,
  D r17, E a withdrawn report, F the 120 s cap, G 10 min asleep, H report then s2idle, I stuck
  after a wake), `e9sw_verdict()` against a reference on 200 000 random clocks, the binding (own
  message, other CPU, SError, soft lockup, truncated, other token); structure: s2idle exclusion
  only for `s2idle_enter()` with interrupts on (and its tracepoints still around the wait), every
  timer start under the lock and no restart from the return, stage 2 after the end of the report,
  CL0 first, nothing printed under the raw lock, the output bound vs the DT record sizes, the
  binding order in the notifier, the token, 0x41c twice, the route exclusion (through every DTS
  include). 478 839 pure checks; 16 ad-hoc mutants (one a DT include carrying the panic-restart
  marker), 16 caught.
- `poweroff-test.py`: + 0x41c PEND_LITTLE, PEND_BIG, set by the DFD preparation (refused),
  4.9's 0xfffffffc (passes); gating on the property, the original policy and the absence of the
  panic-restart marker/Kconfig checked in the source. 666/668 checks; 33 mutants (3 new), 33
  caught.

**Build** (branch resume-a at 72734611a, out dir `/mnt/ssd/r13-sol-out`, config unchanged
crownlte-int14.config 31502178): Image 822d2d8fbbb00636cce9cdce56b518bfcdbe81f1a932d6668fe4f55e9e13157b
(33742856 bytes), vmlinux 34d27f08db25e22010d4a185e73dc4773bd17ad36314b69568a5064bc7c81f7a, System.map
eecef2397dad20b32e3f9df82329ccb701c801d8f662b7e75421982a6d406afb; trial DTB
`exynos9810-crownlte-romram-v23a-int16-sleepu.dtb` b5bd6b9b203a79cc63a54fa11998626c604d72e217a6d599e5f351c4f99eaf8b,
byte-identical to 19.4's (only dtsi comments changed). Saved together in
`/mnt/ssd/int16-tools/ko-sleepu-r18-pre` (refreshed, 76 MB). W=1: `s3c2410_wdt.o`,
`exynos9810-sleep-watch.o`, `exynos9810-diagnostic-restart.o`: 0 warnings. Build-only, not run.

### 19.6 Fix round 3 (Sol review R2, 2026-11-26)

R2 found one NORMAL and four FAULT items; the lead decided the budget and the s2idle question.

- **Budget 60 s, cap 180 s** (R2 #1, NORMAL). The r17 GIC livelock (a CPU that stops scheduling)
  is already caught by `softlockup_panic=1` at ~20-24 s, and the panic notifier gives that panic
  the CL0 final stop inside a cycle; the watch no longer has to beat it. It is for stalls where
  the CPUs still schedule, and it must leave a slow but recoverable callback alone: UFS resume's
  START STOP UNIT runs 10 s per attempt, 3 attempts (`ufshcd_execute_start_stop()`: timeout
  `10 * HZ`, `allowed = 2`), 30 s inside one callback with no PM event; a host reset/restore can
  retry up to `MAX_HOST_RESET_RETRIES` 5 times. DT budget `samsung,cycle-budget-ms = <60000>`
  (twice the START STOP run, > 160x the slowest healthy cycle); cap `E9SW_CAP_MS` raised 120 ->
  180 s so the cap still leaves three budgets (budget range now 2-90 s). An r17-type stall where
  the CPUs still schedule now acts at last progress + 60.3 s.
- **CL0 armed through s2idle, trial only** (R2 #4, owner-delegated). The trial dtsi sets
  `samsung,keep-armed-in-suspend` on `watchdog@10050000` (the daily `sleep1.dtsi` keeps
  `keep-armed-in-deep-suspend` only, so daily behaviour is unchanged). An s2idle suspend now loads
  the 60 s suspend count instead of stopping CL0; every s2idle step of the trial plan has its PMIC
  RTC wake alarm at 15 s, and resume restores the run-time timeout and pets. A missed wake, or a
  stall with every tick frozen (where the watch is blind), ends in a CL0 reset at <= 60 s, which
  boots Lineage. Note: the plan line's `wdt armed/not armed` field reports deep entries only, so
  an s2idle step still prints `not armed 0 s`; the probe line `system suspend keeps it armed
  (timeout 60 s while suspended)` is the evidence. Any longer s2idle stay in the trial (none in
  the plan) would be reset too.
- **Re-assert right before the panic and in the panic notifier** (R2 #3). A suspend section that
  held `wdt->lock` past the recovery's 100 ms bound and had passed its ownership check could stop
  and mask CL0 *after* a successful lockless proof and wedge before its re-check. The recovery
  (`s3c2410wdt_crownlte_stop_petting_rearm()`) is now idempotent: the first call takes CL0
  (`wdt->rescue`, `mb()`, before any write) and loads its own timing; every later call is a
  **re-assert**: routing, counter on, tick and WTDAT compared with the backstop and rewritten
  (with a WTCNT reload) only where they differ, then proven again (`CL0 re-assert (<when>): reset
  PROVEN, due within 60 s; ...; repaired: <why>`). Stage 2 re-asserts after the report, right
  before `panic()`; the panic notifier re-asserts for the watch's own panic too, after
  `panic_other_cpus_shutdown()` (kernel/panic.c runs it before the notifier chain), so that last
  pass runs with the other CPUs stopped. A re-assert of an intact rescued counter writes nothing
  (it never pets).
- **The recovery's own timing, always** (R2 #6). It no longer adopts the registers: the backstop
  tick, WTDAT and count come from probe (`wdt->backstop`; if the heartbeat cannot be computed,
  the longest count the block has, prescaler 256 x 0xffff), and the first call writes them with
  a WTCNT reload unconditionally after publishing `rescue`, also under a deadline or after an
  earlier final stop (19.5's "no slowing" exception is gone: the panic=30 restart comes first and
  CL0 at 60 s is the backstop). The repair of a running counter whose tick or WTDAT a racing
  section changed reloads WTCNT too. `rescue_set/rescue_wtcon/rescue_wtdat` are gone.
- **Stacks bounded** (R2 #7). `sched_show_task()` (whole stack, unaccounted) is replaced by
  `stack_trace_save_tsk()` of at most `E9SW_STACK_DEPTH` 10 frames per task, printed as one
  `stack <comm>:<pid>: <frames>` line through `e9sw_emit()`, which counts the bytes really
  printed against the 10 KiB bound and drops what does not fit; up to 4 tasks (`E9SW_STACKS`).
  The CL0 lines printed outside `e9sw_emit()` (the s3c2410-wdt lines of the final stop and of the
  re-assert, and the re-assert's CL0 line) are reserved up front (`E9SW_WDT_RESERVE` 1024).

**Timeline** (replaces 19.5's): last PM progress at T -> report at T + 60 s of awake time ->
+0.3 s, if still no progress: CL0 owned by the recovery, backstop (60 s) loaded and proven, the
rest of the report, CL0 re-asserted and proven, `panic()` bound by its message -> notifier
re-assert with the other CPUs stopped, dmesg record -> +30 s `panic=30`: guard's checked SWRESET
-> normal boot -> shim -> Lineage. If refused or no reset: CL0 at <= 60 s after the last reload
-> Lineage. A CPU that stops scheduling: soft lockup panic at 20-24 s -> notifier final stop ->
refused restart -> CL0 at 60 s -> Lineage. A stall inside s2idle with ticks frozen: CL0 at <= 60 s
after the suspend -> Lineage.

**Host tests**:
- `crownlte-wdt-rearm-test.py`: + the backstop loaded under a deadline and after an earlier final
  stop with a 1 s run-time tick written before publication; an interrupted resume writer (1 s tick
  and reload) landing while the recovery waits for the lock, and between its writes and its proof,
  then either its own re-check or (wedged) the re-assert restores the backstop with a reload; a
  suspend writer that stops and masks after a successful lockless proof and wedges (the re-assert
  switches CL0 back on), and one landing before the proof (second pass); a re-assert of an intact
  counter writes nothing. 200 250 checks; 23 mutants, 23 caught (5 new: no forced load, re-assert
  forces, keeps the found tick, repair without a reload, ownership never published).
- `e9810-sleep-watch-test.sh/.c`: trial budget >= twice the UFS START STOP run and <= half the
  180 s cap; J two 30 s START STOP runs, K a callback of budget - 1 s, L progressing host resets:
  no act; the re-assert after the stacks and before the panic flag, the notifier's re-assert,
  no whole-stack dump, bounded stack lines through `e9sw_emit()`, the reserve, the trial-only
  `keep-armed-in-suspend`. 482 967 pure checks; 10 ad-hoc mutants, 10 caught.
- `poweroff-test.py` unchanged: 666/668 checks, PASS.

**Build** (out dir `/mnt/ssd/r13-sol-out`, config unchanged crownlte-int14.config 31502178): Image
8d54d7c483035b2ff7ec43c9a4d670f650ee386ef2562d0930f48b500a876282 (33742856 bytes), vmlinux
b0225d4fdde91e3bcc2ef8fc294f1af432dfb45bb4f406a09b8e7571f614ca1e, System.map
d4c98b0a58e42ddcd409314685de61e6a239c82961b783bccb28409cbedd9686; trial DTB
`exynos9810-crownlte-romram-v23a-int16-sleepu.dtb`
6f1a5760d17414c45601c200cb7705dd8c2cb345526569321c991bd16acdc457 (vs 19.5's: only
`keep-armed-in-suspend` on the watchdog and the budget 0xea60). Saved together in
`/mnt/ssd/int16-tools/ko-sleepu-r18-pre` (refreshed). W=1: `s3c2410_wdt.o`,
`exynos9810-sleep-watch.o`, `exynos9810-diagnostic-restart.o`: 0 warnings. Build-only, not run.

### 19.7 Fix round 4 (2026-11-26): the CL0 window, the soft lockup route, STACKTRACE

- **CL0 window** (HIGH FAULT). With CL0 kept counting through s2idle (19.6), a missed 15 s wake
  alarm while a CPU still runs timers and schedules left the watchdog core's worker (and any
  user-space `/dev/watchdog` keepalive) reloading CL0, and the watch's own timer is cancelled in
  `s2idle_enter()`: nothing reset the phone. Now the watch holds a window from its arming at
  `dpm_prepare` to the end of `dpm_complete` (`s3c2410wdt_crownlte_sleep_hold()`, set and
  released under `wdt->lock`). In it `.ping` and `.start` of the watchdog core return `-EBUSY`
  with nothing written, `.stop` and `.set_timeout` refuse as under a deadline, all decided under
  the lock the window is set under, so no core or user ping lands after the window began. CL0
  runs on the window's own count, budget + `E9SW_CL0_MARGIN_MS` = 80 s (block maximum 82 s at
  26 MHz; computed at the watch's probe, `s3c2410wdt_crownlte_hold_setup()`, the probe warns if
  it leaves < 5 s over the budget), loaded with a reload when the window opens; the kept-armed
  suspend keeps that count instead of 60 s and its resume restores it. Reloads in the window:
  PM progress (`s3c2410wdt_crownlte_hold_pet()` from the watch's tracepoints, at most once per
  second, outside `e9sw.lock`; s2idle wake included), the suspend driver's pings around its
  firmware call, the driver's own suspend/resume. At the end the run-time timing (30 s) comes
  back with a reload (only shortened, without one, after a final stop; untouched once the
  recovery owns CL0) and the core pets again. So a cycle without progress resets 80 s after the
  last reload, and an awake stall is still the watch's: its act comes at 60.3 s after the last
  progress, CL0 not before 79 s.
- **Keepalive in flight after the proof** (LOW): covered for core and user keepalives (none can
  pass the lock-held check once the window is set, and the window precedes any recovery in the
  cycle). The writers left (progress pet, suspend driver ping, own suspend/resume) check
  `rescue` under the lock; only a holder wedged past the recovery's 100 ms bound could land one
  WTCNT reload after a proof, which postpones the reset by at most one backstop count (the
  recovery set `wdt->count` to it) and never stops or masks it.
- **Soft lockup panic route** (lead addition). With `softlockup_panic=1` an r17-type stall
  panics at 20-24 s, before the watch's report. The panic notifier now, for every panic inside
  an armed cycle that is not the watch's own, prints a compact report first, then the CL0 final
  stop: the panic CPU's line (interrupted pc, GICC HPPIR/RPR, its banked SGI/PPI pending/active,
  its 3 busiest IRQs since `dpm_prepare`), for every other CPU whether it stopped for the panic
  (`cpu_online()` after `smp_send_stop()`: still online = did not answer, interrupts off?) and
  its busiest IRQs (kstat counters are memory), the distributor's pending+enabled and active
  SPIs, the callbacks in flight. Not included: the other CPUs' pc and banked GIC state (only
  readable on them; no IPI to stopped CPUs); the soft lockup report already printed the stuck
  CPU's registers. No blocking: `e9sw.lock` and the irq_desc locks by bounded trylock (1 ms),
  output through `e9sw_emit()` within the 10 KiB bound with room kept for the CL0 lines. The
  detector's panic inside a cycle is bound like the watch's own (`e9sw_panic_kind()`: a cycle
  armed, exactly `"softlockup: hung tasks"` as in `kernel/watchdog.c`, hard interrupt context,
  `TAINT_SOFTLOCKUP` set), so the guard's checked SWRESET (trial DT property, panic CPU, CAL,
  revision, INFORM, 0x41c, DFD) returns the phone at `panic=30`; CL0 (60 s backstop) stays
  behind it. Any other panic keeps its restart refused.
- **STACKTRACE=n build** (MED NORMAL). The stack lines moved into `e9sw_task_stacks()` under
  `#ifdef CONFIG_STACKTRACE` (else one "not available" line). Proof: this config cannot turn
  STACKTRACE off (KFENCE and STACKDEPOT select it), so the object was compiled with kbuild's exact
  command line plus `-include` of a header that undefines `CONFIG_STACKTRACE`: HEAD fails
  (`:598` `stack_trace_save_tsk` undeclared), the fix compiles without warnings.

**Timeline**: awake stall -> report at last progress + 60 s -> +0.3 s CL0 backstop, panic ->
+30 s SWRESET -> Lineage (CL0 60 s after the act as backstop). CPU stops scheduling -> soft
lockup panic 20-24 s -> notifier: bound, CPU/GIC report, CL0 final stop -> +30 s SWRESET ->
Lineage. Missed s2idle wake or frozen ticks -> no reload -> CL0 80 s after the last one ->
Lineage. Other panic in a cycle -> report, CL0 final stop, restart refused -> CL0 60 s.

**Host tests**: `crownlte-wdt-rearm-test.py` + without the window core pings keep a missed wake
alive (the fault); in it core and user pings/start/stop/timeout refused and CL0 resets 79-81 s
after the suspend's reload; a healthy cycle restores 30 s with a reload and the core pets again;
stalls right after the window's, the suspend's and the resume's reload are not reset before
60.3 s; progress keeps a 600 s cycle alive; the window's end after the recovery and after a
final stop. 200 336 checks; 34 mutants, 34 caught (11 new). `e9810-sleep-watch-test.sh/.c` +
the soft lockup binding (each condition, message variants), window count vs trial budget and
block maximum, pet rate; structure: window before arming / after the timer, pets outside the
lock, ops gated, report before the CL0 stop with only a bounded trylock and no IPI, the
`kernel/watchdog.c` panic line, the STACKTRACE guard. 482 995 checks; 9 ad-hoc mutants: 8 caught,
1 equivalent (`timeout_s >= 0`: a zero count never meets the margin).
`poweroff-test.py` PASS. Build, hashes: `/mnt/ssd/int16-tools/ko-sleepu-r18-pre/PROVENANCE`
(DTB unchanged: comments only).

### 19.8 Fix round 5 (Sol review R4, 2026-11-26): the window's end, s2idle after the plan, notifier order

- **Window end vs the watchdog core's next ping** (HIGH NORMAL). In the window `wdd->timeout` is
  the window's 80 s, so a core ping refused there (`-EBUSY`) still had the core reschedule its
  worker half that later (`watchdog_dev.c` `__watchdog_ping()` -> `watchdog_update_worker()` ->
  `watchdog_next_keepalive()`: no `max_hw_heartbeat_ms`, not opened, so `timeout / 2` = 40 s).
  The window's end then reloaded CL0 with the 30 s run-time timing and nothing pinged before
  the reset: a reset ~30 s after a successful resume. Now the window's end keeps CL0 on the
  window's count and reloads it (80 s, twice the core's worst next ping), and sets
  `hold_restore`; the run-time timing (`hold_saved`) comes back with the first reload outside the
  window (`__s3c2410wdt_hold_restore()` in the keepalive's own `wdt->lock` section), so a core
  ping restores 30 s before the core computes its next ping from `wdd->timeout` (15 s again).
  Other paths: a refused ping (deadline passed) and the final stop without a reload only switch
  to the faster run-time tick (shortens), the final stop with its reload uses the run-time count
  (`s3c2410wdt_crownlte_stop_petting()` reports 30 s); any explicitly set timing (user
  `set_timeout`, restart, kept-armed suspend/resume) replaces the pending restore; a kept-armed
  suspend outside a window resumes to the run-time timeout; a second window keeps the run-time
  timing saved; nothing changes once the recovery owns CL0. A driver-only fix: the window ends
  in tracepoint context (preemption off), where the core's mutex cannot be taken for an
  immediate kick.
- **s2idle after the trial plan** (MED NORMAL). The trial DT kept CL0 armed through every s2idle
  (`samsung,keep-armed-in-suspend`), so after the plan a healthy s2idle with no alarm due (Power
  pressed later) reset at ~80 s. The trial dtsi now sets `samsung,keep-armed-in-deep-suspend`
  and the new `samsung,keep-armed-in-plan-s2idle`: s2idle is kept armed only while the sleep
  platform's plan runs (`s3c2410wdt_crownlte_plan_s2idle()`, told by `e9s_plan_prepare()` before
  every cycle with `e9s_plan_running()` and `false` when the plan is done; every plan step has
  its wake alarm). After the plan s2idle stops CL0 as in the daily kernel (window, recovery and
  the deep keep-armed path unchanged; the recovery's re-arm already switches an s2idle-stopped
  counter back on). `samsung,keep-armed-in-suspend` (the S0 diag DT) is unchanged.
- **Panic notifier order** (HIGH FAULT). The compact CPU/GIC report ran before the CL0 final
  stop: an MMIO read that stalls in it (GIC CPU interface, distributor) meant neither the CL0
  re-arm nor the return to `panic()` for the SWRESET. Now, inside a cycle, the proven CL0 final
  stop and its lines come first, before any output or register read of the report; the watch's
  own panic re-asserts CL0 before its line. A stall in the report then loses the report only;
  CL0 resets within its 60 s backstop. Stage 2 already had this order (CL0 first, then the
  report, the re-assert, the panic). Stage 1 (the stall report) runs inside the window, where
  CL0 counts on 80 s, except while s2idle has it stopped after the plan (a CPU wedged on MMIO
  there is outside what this trial watch covers, as in the daily kernel).

**Timeline**: unchanged from 19.7, plus: healthy resume -> window end (CL0 80 s, reloaded) ->
the core's next ping (at most 40 s) -> 30 s timing and 15 s pings again. After the plan: s2idle
with CL0 stopped, any length. Panic in a cycle -> CL0 final stop (proven) -> report -> restart.

**Host tests**: `crownlte-wdt-rearm-test.py` now also runs the watchdog core's own scheduling
(`watchdog_dev.c` functions cut out as built, on a monotonic clock frozen while asleep): the
reviewer's sequence (boot ping, window, kept-armed plan s2idle, resume, the core's ping refused
and rescheduled 40 s out, window end) has no reset in 400 s and the core back to 15 s pings
(with the old window end: reset 30.00 s after it); user space pinging every 10 s; a second
window before any ping; final stop (30 s); a passed deadline (shortened, no reload); a user
timeout; a kept-armed suspend outside a window; the recovery with a restore due; s2idle after
the plan (600 s asleep, no reset), deep after it kept armed, a missed plan wake reset at 80 s,
`keep-armed-in-suspend` and the daily rule unchanged. 200 435 checks; 45 mutants, 45 caught (12
new; the fix4 window-end rescue mutant retired: that check now sits in the restore too). `sleepu-plan-test.py`: the watchdog told before every cycle and when done; 195 checks, 30
mutants, 30 caught (3 new). `e9810-sleep-watch-test.sh`: notifier CL0 first (no output or read
before it; fails on the previous order), own-panic re-assert before its line, the trial DT
properties, the plan hook calls and rule. 482 995 checks, structure OK. `e9810-sleep-test.sh`
and `poweroff-test.py` pass. W=1 clean for the three objects. Build, hashes:
`/mnt/ssd/int16-tools/ko-sleepu-r18-pre/PROVENANCE` (DTB changed: the watchdog property only).

## 20. r18: the deep-resume interrupt storm, and the GPIO pads before the pad retention release (2026-11-26)

r18 (`int16-sleepu-r18-run-20261126-092728`, resume-a 214d6419d): step 1 (s2idle 15 s) PASS. Step
2 (first deep SYS_SLEEP cycle): the CPUs thawed (`thaw: done, 8 of 8 CPUs online` 203.643 s), the
resume ran through noirq, early and into the resume phase, the last PM progress was the UFS W-LU
resume at 204.257 s, then nothing. Soft lockup on CPU0 at 232.02 s, the watch's report, the
checked SWRESET at 262.07 s, Lineage (the r18 return route worked, no button). The panic record
(`pstore/dmesg-ramoops-0`) says:

- `cpu0 swapper/0:0 at arch_local_irq_enable+0x4/0x8; ... IRQs: 80(hw 454 10840000.serial)+10456478
  88(hw 432 spi-s3c64xx)+199992 109(hw 2 madera IRQ)+99996` and `GIC SPIs pending+enabled: 1:
  454(irq 80 10840000.serial)->0x1`: CPU0 idle, livelocked by the BT UART (ttySAC1, SPI 422) at
  ~370 000 interrupts/s. Its handler `s3c64xx_serial_handle_irq()` (`samsung_tty.c:933`) returns
  IRQ_HANDLED whatever `UINTP` holds, so the spurious detector never stops it (the r17 loop of
  19.1-19.2, which had no device name).
- `irq 109: nobody cared` at 226.17 s, `handlers: irq_default_primary_handler threaded
  regmap_irq_thread`, `Disabling IRQ #109`: the CS47L93 codec IRQ (gpa2-2, level low, chained
  through `exynos_irq_eint0_15`) asserted ~100 000 times while the codec's regmap-irq thread found
  nothing to handle (two SPI transfers per try: `spi-s3c64xx` 199 992).
- In resume_noirq (203.644-204.084 s): `exynos9810-pcie 116a0000.pcie: link is not up, try count:
  1..10`, `LTSSM: 0x00`, `poweron failed: -32`, `resume_noirq exynos9810-pcie 116a0000.pcie:
  440419 us FAILED`; after the s2idle step the same RC came up in 101 ms.
- `i2c i2c-1: Transfer while suspended` (`muic_poll`, 203.80 s, in resume_noirq): separate, see
  20.5.

### 20.1 Root cause: the CAL releases the pad retention before the GPIO registers are back

- **What SYS_SLEEP does to the pads.** The APM's SLEEP down sequence latches the pads
  (`soc_sequencer_sleep_down`, `flexpmu_cal_system_exynos9810.h:2655-2660`: PAD_RETENTION TOP,
  SPI, BOOTLDO_0/1, PCIE, UART to 0), then resets the TOP logic (`TOP_BUS_CONFIGURATION`,
  `LOGIC_RESET_CONFIGURATION`) and powers FSYS0 off. PERIC0, PERIC1 and FSYS1 sit in TOP: their
  registers come back at reset values (the CAL saves and restores their CMU registers for that
  reason, `save_sleep`, e.g. `QCH_CON_GPIO_PERIC1_QCH`). The APM's up sequence releases only the
  UART group (`soc_sequencer_sleep_up`, :2696). TOP, SPI, BOOTLDO_0/1 and PCIE are released by
  the kernel's `cal_pm_exit(8)` (`exit_sleep`, :1272-1277), which the sleep driver runs in
  syscore resume (`e9s_syscore_resume()`, before any device resume).
- **6.12 restores the GPIO registers too late.** Mainline samsung pinctrl saves and restores the
  pad registers (CON, DAT, PUD, DRV, CON_PDN, PUD_PDN of every bank with a power-down config) in
  `suspend_late`/`resume_early` (`SET_LATE_SYSTEM_SLEEP_PM_OPS`), and the 9810 data has no
  `retention_data` (the CAL owns the release). So from the CAL exit (syscore resume) to the
  pinctrl `resume_early` the pads of PERIC0/PERIC1/FSYS0/FSYS1 run on their reset configuration
  (inputs with the reset pull, no output driven) for the whole resume_noirq phase: 440 ms in r18
  (the PCIe retries). In r18 the pinctrl resume ran at 204.148 s (`samsung-pinctrl
  14050000.pinctrl: exynos9810 EINT filters after resume`, right after `deep cycle 2:
  resume_early`), after the PCIe failure.
- **4.9 had the order right.** K49 `pinctrl-samsung.c` saves and restores the same registers in
  syscore (`samsung_pinctrl_suspend()`/`_resume()` :1335-1386, for the controllers with a
  `suspend` hook: ALIVE, CHUB, CMGP, FSYS0, FSYS1, PERIC0, PERIC1), registered at
  postcore_initcall (:1697-1701) "at an earlier initcall level than any arch-specific init calls
  that install syscore ops that turn off pad retention (like exynos_pm_resume)" (:1692-1695);
  `exynos_pm_syscore_ops` (the `cal_pm_exit()`) are registered at arch_initcall
  (`exynos-pm.c:626,640`) and so resume after it. Its resume comment: "we're called before pad
  retention is turned off" (:1275-1281; the same words survive in mainline, no longer true here).
- **The pins in that window** (r18 DTB 24471cfc): codec `reset-gpios = gpg1-0` (PERIC0) and its
  SPI bus gpp0-4..7; `wlan-reg-on-gpios = gpg0-5` (PERIC0); PCIe `perst-gpios = gpf2-2` and
  CLKREQ gpf2-0 (FSYS1); the BT power expander PCAL6524's RESET# = gpg3-6 (PERIC1, active low,
  bootloader-configured, `bluetooth-port.md`: "No reset-gpios; gpg3-6 ... is only read"); BT_WAKE
  gpg2-0. The BT UART pins themselves (gpq0-0..3) and all wake EINTs (gpa*) are in ALIVE: their
  registers are not reset (no power-down config, never in the snapshots).

What follows from it, ranked by the strength of the evidence:

1. **PCIe RC0 after deep (probably the same cause, through WL_REG_ON; not measured).**
   Corrected in fix round 2 (Sol R1-4, 20.6): the two pins differ. PERST# (gpf2-2) is not the
   problem by itself: the RC's power-on selects its `default` pinctrl state, which remuxes
   gpf2-2 to an output, before link training (`ex_poweron_locked()`, `pcie-exynos9810.c:1229`
   on b0d2996be), and drives it from there through gpiolib (`ex_establish_link()`). WL_REG_ON
   (gpg0-5) is the strong candidate: nothing in the PCIe path drives it, so on its reset
   configuration (an input with the reset pull) the BCM4361's Wi-Fi core is unpowered while the
   RC trains: LTSSM stays 0x00 ten times, -32. After s2idle (no reset, no retention) the link
   comes up. r18 measured neither pin; r19 logs both at RC0's resume_noirq entry (20.6 item 4).
2. **madera IRQ 109 (same cause, strong).** The codec's RESET line (gpg1-0) loses its driven
   high in the window: the CS47L93 resets behind the driver's back, its IRQ registers and masks
   go to defaults, the regmap-irq thread (cached masks) finds nothing it owns and returns
   IRQ_NONE, the line stays low: 100 000 unhandled, `nobody cared`, IRQ 109 disabled for the rest
   of the boot (jack detection and the codec's other IRQs dead). Deep-only: s2idle keeps the
   registers.
3. **The BT UART storm (same cause, inferred; r19 must confirm).** In the window the expander's
   RESET# (gpg3-6) is no longer driven high; the PCAL6524 resets, its port 0 becomes inputs and
   BT_REG_ON (P0_7) drops: the BCM4361's Bluetooth is powered off, and nothing re-programs the
   expander afterwards (the BT driver writes it only on rfkill transitions; `bt_reg_on_state`
   keeps saying ON). The HAL keeps ttySAC1 open: its resume (`uart_resume_port()` ->
   `s3c64xx_serial_startup()` :1206, `request_irq()`) re-enables the RX interrupt in the resume
   phase, where PM progress stopped (204.257 s), and the receiver, no longer fed an idle line by
   the chip, interrupts once per character time: ~370 000/s is in the range of a per-character
   rate at the HAL's 3 Mbaud (300 000-375 000/s). Ruled out as the cause: lost UART registers
   with the IRQ unmasked early (the IRQ is requested only by startup, after `UINTM = 0xf`;
   `s3c24xx_serial_resume_noirq()` :2097 writes `UINTM` 0xf after the shutdown at suspend), the
   UART pin configuration (ALIVE, kept), a gated clock (the CAL exit restores the PERIC1 CMU
   before any device resume). r18 has no register or line level of the UART or the expander, so
   this link is the only one not seen directly: r19 decides it (20.4).

One cause covers all three (PCIe through WL_REG_ON, for r19 to confirm). The storm then starved
CPU0 for good (19.1), and the resume waited on something that needed CPU0 (the PM task was in no
device callback, 20.3).

### 20.2 The fix (daily code path)

Fix round 2 (20.6) supersedes the details below where they differ: the controller slots and the
per-controller snapshot check (refusal renamed `gpio-pad-snapshot-incomplete`), the retries, the
restart after an incomplete restore, `resume_early` after a complete one, and the line formats.

- `pinctrl-samsung.c`: `samsung_pinctrl_sys_sleep_save()` / `_restore()`: the pad registers of
  the controllers flagged `sys_sleep_pads` in their SoC data (`pinctrl-exynos-arm64.c`: 9810
  FSYS0, FSYS1, PERIC0, PERIC1; every bank with a CON_PDN field, mainline's own "lost" test),
  the second CON register included. The restore writes DAT first and CON last (a pin that is not
  latched never drives a stale level), reads back everything but DAT and counts mismatches; the
  snapshot is used once. No printk (interrupts off), no lock in the walks (the list is filled at
  probe, never shrinks, `suppress_bind_attrs`; probing is blocked from dpm_prepare on). The EINT
  registers and the `suspend_late`/`resume_early` snapshot stay as they were (s2idle unchanged).
- `exynos9810-sleep.c`: `.enter` takes the snapshot after its last checks, before the CAL arm
  (CPU0 alone, interrupts off, every device suspend callback done: the values the pads latch, as
  4.9's syscore save). No snapshot (no controller bound, a clock error): **refused**,
  `E9810_REF_PADS` (`no-gpio-pad-snapshot`), `deep refused: no GPIO pad snapshot (<n>): ...`.
  Syscore resume writes it back after a firmware call, **before** `cal_pm_exit()` /
  `cal_pm_earlywakeup()`; anything short of every bank written and read back (`e9810_pads_ok()`)
  is a **fault** (`E9810_FAULT_PADS`, `gpio-pads-not-restored`: deep sleep off for the boot; the
  CAL exit still runs). Line (under the CPU_SUSPEND line's log limit, always on a fault):
  `sleep: deep: GPIO pads restored before the CAL exit (pad retention release): 17 of 17 banks,
  0 registers did not read back` (`NOT restored`, `before the CAL earlywakeup` as they apply).
  17 banks: gpf0; gpf1, gpf2; gpp0-gpp3, gpg0-gpg2; gpp4-gpp6, gpc0, gpc1, gpd0, gpg3.
- Not done: masking or rate-limiting the UART (a defensive measure would hide the cause); no DT
  change; no PMIC, charger, firmware or expander write.

### 20.3 The missing `in flight:` line (trial watch, fix6)

The panic notifier's report listed only running device PM callbacks (`e9sw_panic_report()`); in
r18 none was running (the flight table was read: no "watch state busy"), so it printed nothing,
not even a count. Stage 2 printed a count but nothing about where the PM task was. Both reports
now always print `in flight: none (no device PM callback runs: the PM task waits outside them,
its stack below)` (or `in flight: not read (watch state busy)` on the panic route), then the
count line, the last completed callbacks (`done:`), the stacks of the in-flight tasks, and the
PM task's: the task of the last device phase event (recorded under the lock in the phase probe),
looked up by pid under RCU: `PM task <comm>:<pid>: state <c>, not in a device PM callback` and
`stack <comm>:<pid>: <frames>`, or `running on cpuN`. Same output bound and stack helper.

### 20.4 What r19 must show

(Updated by fix rounds 2, 3 and 4, 20.6, 20.7, 20.8.)

- Step 2 (deep), in the lines flushed before the first CPU_ON: `sleep: deep: GPIO pads restored
  before the CAL exit (pad retention release): 17 of 17 banks (FSYS0 1 FSYS1 2 PERIC0 7 PERIC1
  7), clock failed 0, 0 registers wrong, 0 retries, 0 banks with output DAT not read back`
  (printed under the CPU_SUSPEND line's log limit, and always when a retry was needed or an
  output's DAT stayed different: either is a finding even when complete).
- Should not appear (a finding, not a fault: the phone resumes): `sleep: deep: GPIO outputs' DAT
  after the pad retention release: <k> of <m> banks still not read back, <n> retries, clock
  failed <mask>` (20.8; flushed with the syscore notes, `pr_info` when k is 0: the writes lost
  while the pads were latched took after the release; `pr_err` when k is not 0), and with k > 0
  `samsung-pinctrl <dev>: <bank>: output DAT still not read back after the pad retention
  release, pins <mask>` at resume_early, one line per bank. The bank and pins say which output
  the board holds or which write the hardware does not take. For gpg0-5 or gpf2 the RC0 pin
  line and RC0's own link failure handling (20.8) come before that line, not after it: RC0
  trains in its resume_noirq callback, and resume_early runs only after every resume_noirq
  callback. (Order corrected in the r19 round, Sol R4 LOW; 21.)
- New, in every deep cycle that went through SYS_SLEEP with RC0 up at suspend (not on an early
  PSCI return, not with Wi-Fi off), before `RC0 resume-noirq power-on` (20.7 item 3):
  `exynos9810-pcie 116a0000.pcie: RC0 deep resume pins: WL_REG_ON gpg0-5 CON 0x1 DAT 1 PUD 0,
  PERST# gpf2-2 CON 0x1 DAT 0 PUD <p>` with Wi-Fi on before the run (the DT's `cfg-wlanen` and
  `pcie0-perst` groups: outputs; WL_REG_ON high; PERST# low since the RC's suspend_noirq
  power-off). With Wi-Fi off RC0 is down at suspend and the line does not appear (no link
  training). `CON 0` (input) on either pin means the restore before the CAL exit missed it: a
  fault of this fix even if the link comes up.
- `exynos9810-pcie 116a0000.pcie: RC0 resume-noirq power-on`, `RC0 endpoint readiness ...`,
  `RC0 resume-noirq link up`; no `link is not up`, `poweron failed`, `resume_noirq
  exynos9810-pcie ... FAILED`, no DHD hang event after the deep cycle.
- No `irq 109: nobody cared`, no `Disabling IRQ`, no soft lockup, no sleep watch report; the
  watch's `deep cycle 2: ... failed 0` summary, the plan's step 2 line and `trial plan: done`.
- Bluetooth: if it was on before the run, it still answers after it (HAL alive, no HCI timeout;
  `bt_reg_on_state` ON). Storm gone with PCIe up confirms 20.1 (3).
- Must not appear: `deep refused: GPIO pad snapshot incomplete`, `deep refused: no checked
  restart route`, `GPIO pads NOT restored`, `gpio-pads-not-restored`, `restarting before any
  device resumes`, `Diagnostic emergency restart`, `system sleep pad slot`.
- If the restore failed anyway (a FAIL of the fix, but the route must work): `sleep: deep: GPIO
  pads NOT restored before the CAL exit ...` with the per-controller counts, then `deep: GPIO pads
  NOT restored (...): restarting before any device resumes`, `s3c2410-wdt: GPIO pads not
  restored: CL0 owned by the recovery, petting stopped for good (first stop: ...), backstop 60 s
  loaded` and `deep: CL0 backstop proven: a reset within 60 s if the restart does not happen`
  (20.7 item 2), about 10 s later `Diagnostic
  emergency restart (GPIO pads not restored after deep sleep) on CPU<n>: normal boot reasons,
  STOP, PMU SWRESET; no device shutdown`, and a normal boot to Lineage without a button.
- If a stall still happens: the report's `in flight:` line, then `PM task <comm>:<pid>: state
  <c>, ...` and its stack before the in-flight tasks' stacks (20.6 item 5), and the HPPIR/SPI
  lines as in r18.

### 20.5 Open items

- `i2c i2c-1: Transfer while suspended` from `muic_poll` during resume_noirq (r18 203.80 s): the
  MUIC poll work is not frozen and reaches the adapter before its resume. Harmless (the transfer
  is refused, one WARN), but the poll should wait for the resume (next item for the MUIC driver).
- The early-wakeup path (`cal_pm_earlywakeup()`) releases no pad group; if the APM ever latched
  the pads and then returned early, they would stay latched. Not seen; the restore runs there too.
- `resume_early` writing the suspend_late snapshot over what resume_noirq callbacks set: fixed
  for deep cycles after a complete restore in fix round 2 (20.6 item 3), for banks with an
  output DAT mismatch too in fix round 4 (20.8); s2idle keeps the mainline behaviour (no
  register is lost there).
- (r19 showed that this one is the fault, see 21; closed in 21.3.)
  `s3c64xx_serial_handle_irq()` returns IRQ_HANDLED with nothing pending (mainline). Left alone:
  it only matters for a stuck line, which is not this fault.

**Host tests**: `e9810-sleep-test.sh`: `e9810_pads_ok()` and the appended refusal and fault (737
checks); the undo harness runs the real `e9s_enter()`/`e9s_syscore_resume()` with mocked pinctrl
calls that assert the snapshot before the CAL arm and the restore after the SMC and before the
CAL exit/earlywakeup: logged clean sleep and early return, three failed snapshots (refused,
nothing armed, nothing restored), a read-back mismatch, a missing bank and -ENODATA (fault, the
exit still runs), a cancel after the snapshot (no restore); 34 undo and 21 thaw-log scenarios.
Mutants: the restore moved after `cal_pm_exit()`, and a 0-bank snapshot accepted: both caught.
`e9810-sleep-watch-test.sh`: fix6 structure in both reports (fails on 214d6419d's driver),
482 995 checks. `e9810-eint-test.sh`, `sleepu-plan-test.py`, `poweroff-test.py` pass. W=1 clean
for `pinctrl-samsung.o`, `pinctrl-exynos-arm64.o`, `exynos9810-sleep.o`,
`exynos9810-sleep-watch.o`. No DT change: the r18 DTB (24471cfc) stays. Build (uart-a, `make
O=/mnt/ssd/r13-sol-out ARCH=arm64 LLVM=-18 -j2 Image`, crownlte-int14.config 31502178
unchanged): Image 54ef23a7d213b19fd220b3697b2d3fc853c230115f8303f76f32891bc0b1a30e (33808392
bytes), vmlinux b5b0d4079f207cfa3dea964d20b3b70b293f35e58e972a9dd0d78b2cd5cbabfa, System.map
2d94e7825733290c8952db8d17ddfc7b2ad484f0f305bd0106bcc620fbac43dd. Build-only, not run, no
review yet.

### 20.6 Fix round 2 (Sol R1 on b0d2996be: CHANGES, 2026-11-26)

Sol R1 confirmed the CAL/4.9 order (20.1) and the r18 timing window, and found five faults.
File:line below are on the fix commit.

1. **HIGH: a failed pad restore still let the phone resume on the released pads, and a clock
   error skipped every later controller.**
   - Restore (`samsung_pinctrl_sys_sleep_restore()`, `pinctrl-samsung.c:1479`): walks the four
     controller slots and never stops early. A clock that does not come up is retried
     (`samsung_pinctrl_sys_sleep_clk()` :1336, `E9810_PAD_TRIES` = 3 enables); if it never does,
     that controller alone is left out (its bit in `clk_failed`, no access without the clock).
     Every register but DAT is read back in the fields of the bank's pins and rewritten until it
     holds, 3 writes at most (`samsung_pinctrl_sys_sleep_verify()` :1411). The save does the same
     per controller. Both report per controller (`struct e9810_pad_stat`: banks, clocks failed,
     registers still wrong, retries).
   - Decision (`e9810_pads_restore_ok()`, `exynos9810-sleep.h:593`): complete only if the
     complete snapshot came back whole, per controller. Otherwise the fault as before (no further
     deep sleep this boot) **and a restart before any device resumes**: syscore resume sets
     `pads_restart` (`exynos9810-sleep.c:1524`); `.wake` (platform_resume_noirq: after the
     CPUs are back, before `dpm_resume_noirq()`) ends with `e9s_pads_restart()` (:1268, :1330).
   - Options weighed:
     a. *Keep the retention latched for the affected group.* Rejected: CAL has no per-group
        exit. `exit_sleep` (`flexpmu_cal_system_exynos9810.h:1237-1278`) is one table ending in
        the six PAD_RETENTION releases; leaving some out is a new, unproven CAL sequence. Which
        group holds which GPIO controller is not documented (TOP most likely holds all four), so
        "the affected group" would be all of TOP: the phone would run on with every TOP pad
        frozen (touch, I2C, codec, BT, Wi-Fi): running on bad pads in another form. And whether
        SWRESET plus sboot clear a latch the kernel left set is unknown: the restart from there
        might not boot.
     b. *Resume normally, then an orderly restart.* Rejected: every driver would resume on the
        wrong pins first (r18: the UART storm livelocked CPU0, where `kernel_restart()` runs);
        `orderly_reboot()` goes through user space, whose reboot command is not the default
        command the restart guard requires.
     c. **Chosen: the proven CAL exit, then a restart from `.wake`.** The CAL exit is the only
        exit ever run, and the restart needs the SoC back. At `.wake` device interrupts are still
        disabled (`resume_device_irqs()` follows the noirq phase), user space is frozen and the
        file systems were synced when this suspend began (`ksys_sync_helper()`;
        `CONFIG_SUSPEND_SKIP_SYNC` is not set), so a restart without device shutdown loses
        nothing an orderly one would keep, and runs no driver against the wrong pins (a device
        shutdown would call every driver's shutdown on suspended devices with those pins). The
        route is the checked emergency restart of the diagnostic restart driver
        (`exynos9810_diagnostic_emergency_restart()`, as audio A2 uses it): normal
        INFORM2/INFORM3, ACPM STOP (best effort, `EXYNOS9810_DIAGNOSTIC_ORIGINAL_RESET=y`), its
        own preparation published, `emergency_restart()`, the priority-255 restart guard
        re-checks and writes PMU SWRESET: a normal boot to Lineage. It first waits up to 10 s for
        `system_transition_mutex`, which this suspend holds (`a system transition is still
        running after 10 s; going on without it`), so the reset follows `.wake` by about 10 s.
   - The route must exist before deep: `.prepare` first calls `e9s_restart_route_ok()` (:927,
     :952): deep only if `exynos9810_diagnostic_restart_check()` passes (context published, CAL
     up, the probe's chip revision, normal boot reasons, DFD dump off); else **refused**
     `E9810_REF_RESTART` (`no-restart-route`): `sleep: deep refused: no checked restart route
     for a failed GPIO pad restore (<why>)`. A kernel without
     `CONFIG_EXYNOS9810_DIAGNOSTIC_RESTART` never sleeps deep.
   - If the emergency restart refuses anyway (state changed after `.prepare`): `panic()`.
     **On the daily DT** (`exynos9810-crownlte-int14.dts`: bootargs `panic=30 ro sched_verbose
     firmware_class.path=/vendor/firmware`; the restart guard node from `romram-v23a.dts`
     without `samsung,sleep-watch-panic-reset`; `sleep1.dtsi` with
     `samsung,keep-armed-in-deep-suspend` on the CL0 watchdog): after 30 s `panic=30` calls
     `emergency_restart()`; the guard (`diagnostic_restart_guard()` ->
     `diagnostic_restart_final()`) finds neither the normal nor the emergency preparation,
     prints `Diagnostic restart prerequisites failed; physical reset required` and returns
     NOTIFY_STOP: no other handler runs, the CPU halts. The reset comes from the CL0 watchdog:
     kept armed through the deep sleep with the suspend timeout (`S3C2410_WDT_SUSPEND_TIMEOUT`,
     60 s; the driver's resume, which brings back the 30 s DT timeout, has not run at `.wake`),
     last pet in syscore resume (`s3c2410wdt_crownlte_ping()`), never pet after the panic (IRQs
     off on the panic CPU, the others stopped): it resets about 60 s after the syscore resume,
     some 20 s after the refused `panic=30` restart: a normal boot. On the sleepu trial DT the
     same: its watch budget is 60 s of awake time without PM progress
     (`samsung,cycle-budget-ms = <60000>`, `exynos9810-crownlte-trial-sleep-watch.dtsi`), not
     15 s, so the watch does not act within the restart's 10 s wait, and after the panic (or a
     halt in `machine_restart()`) no CPU runs it. Fix round 3 (20.7 item 2) loads the CL0
     backstop in `e9s_pads_restart()` itself, on both DTs, before the restart is tried.
   - Not covered: a latch across boots. If a register never reads back (a hardware quirk, not a
     lost write), every boot's first deep cycle would restart the phone. r19's counts (retries,
     registers wrong) show it; deep is not the daily default yet (section 1).

2. **MED: one failed pinctrl probe left a positive bank count, so a partial snapshot passed.**
   The four controllers carry their slot in the SoC data (`sys_sleep_slot = 1 +
   E9810_PADS_FSYS0` ... `PERIC1`, `pinctrl-exynos-arm64.c`; a slot taken twice or out of range
   is refused at probe with `system sleep pad slot <n> invalid or taken`). `.enter` requires
   `e9810_pads_snapshot_ok()` (`exynos9810-sleep.h:575`): every slot bound and saved with exactly
   its banks (FSYS0 1, FSYS1 2, PERIC0 7, PERIC1 7: 17) and no clock failure; else **refused**
   `E9810_REF_PADS` (`gpio-pad-snapshot-incomplete`): `sleep: deep refused: GPIO pad snapshot
   incomplete (<n> of 17 banks: FSYS0 <a> FSYS1 <b> PERIC0 <c> PERIC1 <d>, clock failed
   <mask>): ...` (`exynos9810-sleep.c:1192`).

3. **MED: the older suspend_late snapshot undid what resume_noirq had driven.** After RC0's link
   training fails, its rollback (`ex_poweroff_locked()`) asserts PERST#; the pinctrl
   `resume_early` then wrote the suspend_late snapshot (taken before the PCIe suspend_noirq) over
   it. Now a complete syscore restore marks the four controllers fresh
   (`pinctrl-samsung.c:1515`: only if every bank came back and read back), and their
   `samsung_pinctrl_resume()` leaves the pad registers alone (:1753, :1773; the EINT side,
   `drvdata->resume`, still runs). The mark is consumed there and cleared in every
   `suspend_late` (:1674) and at every save: s2idle, an incomplete restore and the other
   controllers keep the mainline behaviour.

4. **MED: the PCIe evidence was overstated** (20.1 item 1, corrected there). Diagnostic for r19,
   read-only, once per boot: at RC0's `resume_noirq` entry (`ex_deep_pins_once()`,
   `pcie-exynos9810.c:1701`, called :1744), in the first cycle whose pad restore ran
   (`samsung_pinctrl_sys_sleep_pin()`, `pinctrl-samsung.c:1550`, returns -ENODATA otherwise:
   s2idle, or a deep cycle refused before the firmware call), one line with the pin names and
   their CON, DAT and PUD fields: `exynos9810-pcie 116a0000.pcie: RC0 deep resume pins:
   WL_REG_ON gpg0-5 CON <c> DAT <d> PUD <p>, PERST# gpf2-2 CON <c> DAT <d> PUD <p>` (a pin that
   cannot be read: `<name> <bank>-<pin> not read (<err>)`). Expected values in 20.4.

5. **LOW: the PM task's stack could be skipped** (`exynos9810-sleep-watch.c:574` on b0d2996be):
   with the PM task in flight behind four other blocked tasks, the stack quota was used up before
   it, and `e9sw_pm_task_stack()` returned ("its stack is above"). Both reports now print the PM
   task's line and stack first (`exynos9810-sleep-watch.c:718`, :1183): `PM task
   <comm>:<pid>: state <c>, in a device PM callback (listed above)` or `..., not in a device PM
   callback`, then the in-flight tasks' stacks, which leave the PM task out (:535).

**Host tests** (all pass):
- `e9810-pad-restore-test.sh` (new): the real pinctrl save/restore and PM ops (extracted between
  `crownlte-sys-sleep` / `crownlte-pm-ops` markers) with the 9810 bank tables and bank type from
  `pinctrl-exynos-arm64.c`, mock MMIO that asserts the controller's clock on every access, 28
  scenarios: slot refusals; complete save; each controller unbound; each controller's clock
  failing at the save and at the restore (the others still saved/restored, nobody fresh); a clock
  and a register write that work on a retry; a register that never takes (bounded, mismatch); a
  stuck bit inside and outside the pins' fields, DAT not compared; DAT-first/CON-last order; the
  snapshot used once; the pin read (-ENODATA before a restore and after the next suspend_late,
  -ENODEV for other banks); resume_early after a complete restore (pad registers untouched, a
  later PERST# change kept, EINT side restored), in s2idle, after an incomplete restore, and a
  stale mark; the slot wiring and the probe order.
- `e9810-sleep-test.sh`: model 810 checks (snapshot/restore predicates per controller, the 17
  banks, refusals appended); undo harness 59 scenarios (new: logged/early/retried restores, 17
  incomplete snapshots refused before the CAL arm, a register wrong, each controller's clock
  failing in the restore with the restart and with the refused restart -> panic, a forged count,
  -ENODATA, a missing CPU reported before the restart, the restart-route refusal) and 21
  thaw-log scenarios; structure: route check first in `.prepare`, the restart last in `.wake`,
  the CAL exit not conditional on the restore.
- `e9810-sleep-watch-test.sh`: 482 995 checks, structure (PM task first, skip) and the new
  `e9810-sleep-watch-stack-test.c`, 7 scenarios running the real stack functions (the PM task in
  flight behind four blocked tasks: its stack first, once; the quota for the others; running;
  not found; nothing in flight).
- `e9810-eint-test.sh` 102, `sleepu-plan-test.py` 195, `poweroff-test.py` 668: pass.
- Mutants, 17 of 17 caught: restore or save stopping at a clock error, no clock retry, no
  register rewrite, fresh after an incomplete restore, resume_early ignoring fresh, the mark
  surviving into the next cycle, a pin read without a restore, the snapshot check accepting any
  banks, the restore check ignoring the per-controller split, no restart at `.wake`, no panic
  fallback, no restart flag, no route check, the PM task's stack after the others, no skip, and
  fix6's early return.

W=1 clean for `pinctrl-samsung.o`, `pinctrl-exynos-arm64.o`, `exynos9810-sleep.o`,
`exynos9810-sleep-watch.o`, `pcie-exynos9810.o`. No DT change: the r18 DTB (24471cfc) stays.
Build (uart-a, `make O=/mnt/ssd/r13-sol-out ARCH=arm64 LLVM=-18 -j2 Image`,
crownlte-int14.config 31502178 unchanged): Image
777257e449e3d16b2763a6be4b8ca18f7db2c8b0d0aed154b7680e5a43804702 (33808392 bytes), vmlinux
3c1f7291a1f37bab753993b6b969651c49323c556eace1a03e04fdf72cfb13e0, System.map
f3bbb8fa4e2bf47281c14016ee0323f91ae854ad6a489fff104a0332d4852774. Build-only, not run.

### 20.7 Fix round 3 (Sol R2 on 91eaecfe6: CHANGES, 2026-11-26)

Sol R2 found no healthy read-back mismatch (CON, PUD, DRV, CON_PDN, PUD_PDN compared over the
pins' fields; DAT and EINT not compared) and four items. File:line below are on the fix commit.

1. **HIGH: a lost DAT write could leave an output low behind a "complete" restore.** DAT was
   never read back (an input's DAT reads the pad), so a lost write to, say, WL_REG_ON's bank
   still counted as complete: the CAL exit released the retention onto the reset level, and the
   fresh mark then skipped that controller's resume_early restore. Now, after each bank's
   registers are back and CON read back, `samsung_pinctrl_sys_sleep_dat()`
   (`pinctrl-samsung.c:1452`, called :1523) compares DAT only for the pins whose snapshot CON
   function is GPIO output (`PIN_CON_FUNC_OUTPUT`, `samsung_pinctrl_sys_sleep_con()` :1427; an
   input, a special function or an EINT is never compared) and rewrites it up to
   `E9810_PAD_DAT_REWRITES` (3) times. A difference that stays is **not** a fault: an output the
   board holds at the other level reads back differently on a healthy phone, so it must not
   restart the phone. It is counted (`struct e9810_pad_stat.dat_mismatch`,
   `exynos9810-sleep.h:578`; not part of `e9810_pads_restore_ok()`), shown in the syscore note
   (`..., <n> retries, <m> banks with output DAT not read back`, `exynos9810-sleep.c:1562`,
   printed whenever it is non-zero), and the bank keeps the pins in `sys_sleep_dat_bad`: this
   cycle's resume_early restores that bank even though its controller is fresh (:1854) and logs
   one line, bank and pin mask only (:1851): `<bank>: output DAT not read back after the deep
   pad restore, pins <mask>`. The mark is consumed there and cleared at every suspend_late
   (:1740) and save (:1387).
   **Replaced in fix round 4 (20.8):** the retry before the release left two faults (all writes
   lost: Wi-Fi off when RC0 trains; the resume_early bank replay could deassert PERST# after
   RC0's rollback). The mismatch is now retried in syscore after the release and resume_early
   no longer writes the bank.

2. **MED: the restart route passed with a SWRESET that cannot reset, and nothing caught it.**
   With a CPU reset disable from SWRESET pending (PMU 0x41c PEND_LITTLE/PEND_BIG) the guard's
   SWRESET resets no CPU and `machine_restart()` halts (`Reboot failed -- System halted`,
   `arch/arm64/kernel/process.c:148`): the `panic()` fallback after a refused restart is never
   reached and only a CL0 watchdog still counting could end it.
   a. `.prepare` (`e9s_restart_route_ok()`, `exynos9810-sleep.c:944`): the restart check
      (`diagnostic_check()`, `exynos9810-diagnostic-restart.c:739`, also used by the emergency
      restart itself and by audio A2, which only refuses to start on it) now refuses with
      `0x41c CPU reset disable from SWRESET pending` (:761; 4.9's 0xfffffffc passes), and the
      CL0 backstop must be able to reset (:949): `s3c2410wdt_crownlte_backstop_check()`
      (`s3c2410_wdt.c:2150`, read-only, process context): the guarded instance, a backstop
      count, the PMU reset routing privately mapped (the re-arm's proof reads it), and every bit
      the SBOOT guard armed on still clear (0x414 WDT-reset CPU disable, DFD dump-GPR and its
      reset-disable bits, the four big and four LITTLE CPU disables, the big non-CPU disable).
      Else **refused** `E9810_REF_RESTART` (`no-restart-route`): `sleep: deep refused: no
      checked restart route for a failed GPIO pad restore (<why>)`.
   b. `e9s_pads_restart()` (:1294) first makes CL0 the backstop the way the trial watch's
      recovery does (`s3c2410wdt_crownlte_stop_petting_rearm()`, :1302: petting stopped for
      good, the 60 s backstop count loaded whatever CL0 held, reset routing on, WTCNT proven
      counting down), logs `deep: CL0 backstop proven: a reset within 60 s if the restart does
      not happen` (or `NOT proven (<err>, faults <mask>): restarting anyway`), then tries the
      restart as before. The restart's SWRESET comes about 10 s later (its wait for
      `system_transition_mutex`); a refused restart panics and a halted one spins, and either
      way CL0 resets about 60 s after `.wake`: a normal boot (INFORM2/INFORM3 normal, DFD off:
      both checked at `.prepare`). This holds on the daily DT and on the trial DT alike; it no
      longer depends on `samsung,keep-armed-in-deep-suspend`.

3. **LOW: the RC0 pin line could be used up.** Once per boot, it went to the first cycle whose
   pad restore ran, also an early PSCI return or a cycle with RC0 down (Wi-Fi off), so r19's
   deep cycle could miss it. Now `ex_deep_pins()` (`pcie-exynos9810.c:1705`) runs only right
   before the resume_noirq power-on (:1747, the deep resume's first link training), and prints
   only in a cycle that went through SYS_SLEEP (`exynos9810_sleep_deep_slept()`,
   `exynos9810-sleep.c:332`: set in `.enter` when the firmware call returned from the sleep,
   cleared at the next deep `.begin`) whose pad restore ran: once per such cycle.

4. **LOW: 20.6 item 1 said the trial watch had a 15 s budget.** The trial DT has 60 s of awake
   time without PM progress (`samsung,cycle-budget-ms = <60000>`); corrected there.

**Host tests** (all pass, run from a frozen copy):
- `e9810-pad-restore-test.sh`: 33 scenarios (5 new): a lost DAT write on an output rewritten
  (complete, fresh, no line); the write lost 3 times, still restored on the third rewrite;
  inputs, a special function and an EINT with a different DAT not compared; a persistent output
  mismatch (bounded rewrites, counted, not a fault, every controller fresh; resume_early
  restores gpg0 alone in PERIC0, keeps a later gpg1 change, logs `gpg0: ... pins 0x20` once,
  consumes the mark); the mark cleared by suspend_late and by the next save.
- `e9810-sleep-test.sh`: model 810 checks; undo harness 67 scenarios (8 new: DAT mismatches
  logged without a fault or a restart, also without a retry; the route refused for the CL0
  backstop, the backstop asked only after the restart check passed; the re-arm before every
  restart, its line, and a failed or missing re-arm still restarting, also into the panic
  fallback) and 21 thaw-log scenarios.
- `poweroff-test.py`: 672/674 checks (new: the route check with 0x41c PEND_LITTLE, PEND_BIG,
  4.9's default, the earlier refusals first, read-only); 36 of 36 mutants caught (3 new).
- `crownlte-wdt-rearm-test.py`: 200 451 checks (new: the backstop check against the PMU model:
  each disable bit refuses with its reason, other bits do not, no mapping, no count, no
  instance, nothing written); 49 of 49 mutants caught (4 new).
- `e9810-sleep-watch-test.sh` 482 995 checks, `e9810-eint-test.sh` 102, `sleepu-plan-test.py`
  195: pass.
- Targeted mutants, 13 of 13 caught by assertions: the DAT check skipped, all pins compared, one
  rewrite short, a mismatch made a fault, not counted, resume_early ignoring the mark, no line,
  the mark not consumed, kept by suspend_late, kept by the save; the route without the
  backstop, the restart without the re-arm, the note not printed for a mismatch alone. (The
  second CON register branch is untested: no 9810 bank has one.)

W=1 clean for `pinctrl-samsung.o`, `pinctrl-exynos-arm64.o`, `exynos9810-sleep.o`,
`exynos9810-diagnostic-restart.o`, `s3c2410_wdt.o`, `pcie-exynos9810.o`. No DT change: the r18
DTB (24471cfc) stays. Build (uart-a, `make O=/mnt/ssd/r13-sol-out ARCH=arm64 LLVM=-18 -j2
Image`, crownlte-int14.config 31502178 unchanged): Image
1158edd9ff7d9e723da9aece20992bb4301ab8aa4981f00cf7d3a6d5d8dabc68 (33808392 bytes), vmlinux
3040dc79ba8bd8e43f2b3f99c78a35b69f30fbecaf3ad8085bbdd5e02688f81d, System.map
4480e0e1ddce29e86f953c6536d42b4ce63399cc99c7f358546cb4f6dc3ebb08. Build-only, not run.

### 20.8 Fix round 4 (Sol R3 on 8874f3e57: CHANGES, 2026-11-26)

Sol R3 found two faults with one mechanism: fix round 3 (20.7 item 1) retried a lost output
DAT write only while the pads were still latched, and handed a remaining mismatch to
resume_early, which then rewrote the whole bank from the older suspend_late snapshot.
File:line below are on the fix commit.

1. **HIGH: all DAT writes lost before the release left Wi-Fi off for RC0's link training.** If
   the restore's DAT write to gpg0 and all three rewrites are lost while the retention holds,
   the CAL exit releases the pads onto WL_REG_ON's reset level, and RC0 trains in resume_noirq
   (`pcie-exynos9810.c:1747`) before resume_early tries again.
2. **MED: the resume_early bank replay could deassert PERST#.** A DAT mismatch in gpf2 made
   resume_early write the whole suspend_late snapshot of gpf2 after resume_noirq, including
   PERST# deasserted, after RC0's failure handler had asserted it (`pcie-exynos9810.c:1029`).
   The 20.7 host test expected that overwrite for a gpg1 change in the same controller.

**One change for both.** The retry moves to syscore, right after the CAL call that releases
the retention and before any device resumes:
- `e9s_syscore_resume()` (`exynos9810-sleep.c:1594`): after `cal_pm_exit()` (or
  `cal_pm_earlywakeup()`, which releases no group, see 20.5; the retry then shows the same
  mismatch) and before the masks, the CPU0 disarm and the thaw, when the restore was complete
  (`pads_ok`) and counted a DAT mismatch, it calls `samsung_pinctrl_sys_sleep_dat_retry()`
  (`pinctrl-samsung.c:1638`). An incomplete restore restarts at `.wake` (20.6) and is not
  retried. A failed CAL exit keeps its own fault and is still retried.
- `samsung_pinctrl_sys_sleep_dat_retry()` takes only the banks this cycle's restore marked
  (`sys_sleep_dat_bad`); a controller with no mark gets no clock enable and no access, so a
  healthy cycle runs as before. For a marked bank `samsung_pinctrl_sys_sleep_dat_late()`
  (:1491) rewrites only the mismatched output pins' DAT bits from the `.enter` snapshot
  (read-modify-write: the other pins' DAT stays as it reads), up to `E9810_PAD_DAT_REWRITES`
  (3) times, compares again and keeps only the pins that still differ. A clock that does not
  come up (`E9810_PAD_TRIES`) leaves that controller's marks and counts them. No printk
  (interrupts off): the result goes to `struct e9s_cycle.pad_late`.
- `samsung_pinctrl_resume()` (:1944): after a complete restore (`sys_sleep_fresh`) the four
  controllers' pad registers are no longer written at resume_early, mismatch or not: no bank
  replay of the older snapshot. The EINT side, s2idle, an incomplete restore and the other
  controllers are unchanged.

**What is still different after the retry (the residual).** It is not a restart: on a healthy
phone a board pull can hold an output's pad at the other level, and a restart would then take
the phone down in every deep cycle. It is counted in a note flushed with the syscore lines:
`sleep: deep: GPIO outputs' DAT after the pad retention release: <k> of <m> banks still not read
back, <n> retries, clock failed <mask>` (`pr_err` when k > 0, `pr_info` when every write took
after the release), and resume_early logs one line per bank, bank and pin mask only (:1941):
`samsung-pinctrl <dev>: <bank>: output DAT still not read back after the pad retention release,
pins <mask>`. Nothing rewrites the pin later in the cycle. If it is WL_REG_ON, RC0's link
training fails as in r18 and RC0's own failure handling applies: the power-on returns -32, the
rollback asserts PERST# (which now stays asserted), and DHD handles the error in its ordinary
PCI resume callback, as the RC driver expects; the phone stays up. If it is PERST#, RC0's
power-on drives it itself before training (the RC's default pinctrl state and gpiod); any other
output keeps its wrong level until its driver writes it. A pad that the hardware does not take after the
release is a hardware fault this code cannot repair; the line names it for r19.

**Host tests** (all pass, run from a frozen copy):
- `e9810-pad-restore-test.sh`: 38 scenarios (5 new, 2 changed): every DAT write lost while
  latched and taken after the release (the restore marks pin 5, the retry writes that bit
  alone, one write, one clock enable in PERIC0 and none elsewhere, the mark cleared,
  resume_early writes nothing, no line); a write lost even after the release (3 more rewrites,
  counted, the mark kept, resume_early writes no register of any of the four controllers and
  keeps resume_noirq's later gpg0 PUD and gpg1 DAT changes, one line `gpg0: ... pins 0x20`,
  consumed); a gpf2 mismatch (taken after the release, and lost for good) followed by RC0's
  rollback asserting PERST#: PERST# stays asserted through resume_early although the
  suspend_late snapshot has it deasserted, and the line `gpf2: ... pins 0x1` only for the
  persistent case; the retry's clock failing (marks kept and counted, nothing written, the
  line); two marked banks in two controllers; a healthy deep cycle: the retry touches no clock
  and no register, resume_early writes nothing.
- `e9810-sleep-test.sh`: model 810 checks; undo harness 71 scenarios (4 new, 3 changed): the
  retry once, after the CAL exit and before the masks are written again; its info note after
  the restore's note when every write took; the error note when one is left, no fault, no
  restart, no CL0 re-arm; the retry's clock failure; after an early return's earlywakeup; after
  a failed CAL exit; none in a clean cycle; none for an incomplete restore (restart as before).
  A structure check pins the call between the CAL call and the masks; 21 thaw-log scenarios.
- `e9810-eint-test.sh` 102 checks, `e9810-sleep-watch-test.sh` 482 995 checks: pass.
- Targeted mutants, 19 of 19 caught (the four sleep-driver ones also by the undo assertions with
  the structure check removed): resume_early replaying a mismatched bank (20.7's behaviour) or
  every bank, the retry writing the whole DAT, writing once, writing without comparing, keeping
  the old mark, not counting, touching controllers with no mark, a clock failure not counted or
  without its slot, banks not counted, no resume_early line; the retry not called, called
  before the CAL call, for an incomplete restore, in every cycle; the note always info, always
  an error; a remaining mismatch made a restart.

W=1 clean for `pinctrl-samsung.o`, `pinctrl-exynos-arm64.o`, `exynos9810-sleep.o`,
`pcie-exynos9810.o`. No DT change: the r18 DTB (24471cfc) stays. Build (uart-a, `make
O=/mnt/ssd/r13-sol-out ARCH=arm64 LLVM=-18 -j2 Image`, crownlte-int14.config 31502178
unchanged): Image 1c06dcb104d4b8b02a9cd699442afe6965629d2d2e0e5eb0598b29303c944790 (33808392
bytes), vmlinux 6c0acb407a05f3708f5499d75f58306225e7ceb38162c44745f8bba6bef37b58, System.map
6f2b73d03c46f7f4998ba1ea730c43c5a5e22ff5d918ac6f1555c308d22fb4af. Build-only, not run.

## 21. r19: the BT UART storm, at the UART's own resume startup (2026-11-26)

### 21.1 What r19 showed

r19 ran uart-a f8a1142e3 (Image 1c06dcb1). Evidence (PC, read-only):
`tools\trial-romram-20261104\int16-sleepu-r19-run-20261126-121849\` (`pstore\`,
`run-sheet-evidence.txt`). Step 1 (s2idle 15 s): PASS. Step 2 (deep), resume from 207.60 s:

- **Fixed by section 20, and it stays fixed.** The pad restore held:
  `RC0 deep resume pins: WL_REG_ON gpg0-5 CON 0x1 DAT 1 PUD 0x0, PERST# gpf2-2 CON 0x1 DAT 0
  PUD 0x1` (207.609 s), `link up: ltssm 0x3bc1b11, GEN1 x1 (max GEN2)`, `RC0 resume-noirq link
  up (LTSSM 0x11)` and `resume_noirq exynos9810-pcie 116a0000.pcie: 125691 us` with no FAILED
  (r18: `poweron failed: -32` after 10 tries). There was no `nobody cared` and no `Disabling
  IRQ`: madera IRQ 109 appears only as the wake (`PM: pm_system_irq_wakeup: 109 triggered madera
  IRQ`).
- **Still there: the BT UART storm, now pinned down.** `watchdog: BUG: soft lockup - CPU#0 stuck
  for 26s! [binder:117_2:2953]` at 232.02 s. The pc is `_raw_spin_unlock_irqrestore`, the lr
  `__setup_irq`, and the stack is `request_threaded_irq <- s3c64xx_serial_startup <-
  uart_resume_port <- s3c24xx_serial_resume <- dpm_resume <- dpm_resume_end <-
  suspend_devices_and_enter`. The watch's report shows `HPPIR 454`, `IRQs: 80(hw 454
  10840000.serial)+10592647` and `GIC SPIs pending+enabled: 1: 454(irq 80
  10840000.serial)->0x1`. The 20.3 fix printed its line: `in flight: resume samsung-uart
  10840000.serial on binder:117_2:2953 (cpu0), 24284 ms`. That is about 436 000 interrupts/s,
  starting at the moment request_irq unmasks the line. Nothing else was in flight (`1 device PM
  callbacks in flight`, 965 completed).
- **Return.** The soft lockup panic was followed by `Sleep watch panic: checked PMU SWRESET on
  CPU0` at 262.07 s, then Lineage, with RECOVERY restored by the harness. After the return
  Bluetooth was on (`bluetooth_on=1`, manager ON, HAL running).

### 21.2 Mechanism: a UINTP latch from the deep reset that nothing acknowledges

The path in r19. Bluetooth was on, so the HAL held ttySAC1 open.

1. **Suspend.** `uart_suspend_port()` (`serial_core.c:2411-2450`) handles the port as not
   wake-enabled: `uport->suspended = 1`, stop_tx, set_mctrl(0), stop_rx, then
   `s3c64xx_serial_shutdown()` (`samsung_tty.c:1215`), which does free_irq, UINTP <- 0xf and
   UINTM <- 0xf, then the clocks are turned off. UCON keeps `S5PV210_UCON_DEFAULT` from
   resetport: RX and TX in IRQ mode, plus **bit 6 RXERR_IRQEN**, so the RX error source is enabled.
2. **Deep.** The UART behind the USIv2 wrapper loses its registers. *Assumed, not read back in
   r19:* they come back at their reset values, UINTM 0 (all four sources unmasked) and ULCON,
   UBRDIV, UFRACVAL, UFCON, UMCON and UCON all 0. With UCON 0, RX, TX and the RX error interrupt
   (bit 6) are all off, and with UMCON 0 the modem interrupt is off. **On these values no UART
   source should be able to set a UINTP bit in the reset window**, so the latch r19 saw is not
   explained by them (see "Which source" below). The wrapper's reset bit is set again, and
   `exynos_usi_resume_noirq()` clears it (`108400c0.usi: USIv2 configured: sw_conf=none
   con=00000000 option=00000003`, 207.735 s). s2idle loses nothing, and no s2idle step has
   stormed (r18 and r19 step 1).
3. **resume_noirq.** The wrapper leaves reset, so the UART runs on its reset values with UINTM
   0. Then the UART's own resume_noirq writes UINTM 0xf (rx/tx_enabled are 0 after the
   shutdown). At f8a1142e3 it writes nothing else, and it clears no pending bit.
4. **resume.** `s3c24xx_serial_resume()` calls resetport, which writes the default UCON and
   resets the FIFOs. ULCON, UBRDIV, UFRACVAL and UMCON stay at their reset values (5 data
   bits, divisor 0) until set_termios, and serial core runs set_termios only after startup.
   `uart_resume_port()` then calls `s3c64xx_serial_startup()`: UINTM <- 0xf, request_irq. From
   the first unmask on, the GIC sees SPI 454 asserted.

**Why the line is asserted with UINTM 0xf.** UINTP is a latch. A source sets its UINTP bit only
while its UINTM bit is 0, and a set bit holds the request until something writes it 1. Masking
it later does not drop it. That is why mainline's init_port and shutdown clear UINTP after
masking, and why 4.9 did the same. 6.12 clears UINTP at probe and at shutdown. Both happen
before the deep reset, and nothing clears it on the way back.

**Why the handler cannot clear it.** `s3c64xx_serial_handle_irq()` (`samsung_tty.c:967`, at
f8a1142e3 the mainline code) reads UINTP. It services and acknowledges only RXD (bit 0) and
TXD (bit 2), and it returns IRQ_HANDLED even when neither was pending. A latched RXD or TXD is
acknowledged on the first entry and cannot latch again under UINTM 0xf. A line that is still
asserted after 10.6 M entries is therefore held by **bit 1 (ERROR) or bit 3 (MODEM)**, or by no
UINTP bit at all, and the handler writes neither (which source set it: "Which source" below). Because the handler returns IRQ_HANDLED,
genirq's spurious-IRQ detector never counts these entries. The detector works in this build:
it disabled madera IRQ 109 in r18, and `noirqdebug` is not on the r19 command line. The result
is a livelock on CPU0 inside the PM task's own request_irq.

**Which source latched is unknown** (corrected in fix round 2, 21.6; the earlier text called
ERROR the likely bit). r19 read no UART register, so the evidence shows neither the bit nor
when it latched. The mechanism above needs a source that sets a UINTP bit while UINTM is 0,
and with the assumed reset values (step 2) none can: UCON 0 turns RX, TX and the RX error
interrupt off, and UMCON 0 the modem interrupt. From resume_noirq on UINTM is 0xf, so a source
can set only its UINTSP bit; f8a1142e3's resetport in resume writes UCON with bit 6 while ULCON
and UBRDIV are still at reset, so RX errors are possible then, but only under the mask. So at
least one assumption is wrong. The candidates, none proven:
- **The reset values differ.** UCON, UMCON or UINTP itself does not come back as 0 after the
  USIv2 reset on this SoC (UCON bit 6 or an RX mode left on, or a UINTP that resets to a
  non-zero value). The restore line at resume_noirq shows UINTP, UINTSP, UINTM and the changed
  mask as the reset left them.
- **The reset or the wrapper's release pulses a source while UINTM is 0.** For example a CTS
  edge (MODEM, 0x8) when the PERIC1 `uart_bt_bus` pads leave retention, or an ERROR from the
  RX pad during the USI's reset and CLKREQ sequencing. This shows as that bit in the restore
  line, with UCON and UMCON at 0.
- **A source sets UINTP under the mask on this IP.** Unlikely: mainline Exynos UARTs mask an
  idle TX through UINTM, and with such a UINTP an idle TX FIFO would storm them. The r20
  startup line's `after the clear ... UINTP` tests it, and startup now fails the port with
  -EIO instead of requesting the IRQ (21.6).
- **No UINTP bit at all.** The level comes from the USI wrapper or the interrupt path, not the
  UART's latch. r20 then shows UINTP 0 after the clear and the line still firing, which the
  handler now leaves unclaimed until genirq disables IRQ 80.
RXD and TXD are not candidates for r19's endless entries: the handler at f8a1142e3 acked both
on every entry. **The r20 register lines (21.4) narrow the candidates down, but not all the
way** (corrected in fix round 3, 21.7); the fix does not depend on them, since every latched
bit is cleared under the mask before request_irq and a bit that will not clear fails the port.

**What r20 cannot tell apart.** Both r20 lines are snapshots taken after the fact: the restore
line at resume_noirq, after the USI wrapper's resume and the pad release, and the startup line
later still. A UINTP bit in them shows that the bit is latched, not when or how it latched. A
UINTP that resets to a non-zero value and a source pulsed during the reset or the wrapper's
release (the first two candidates) leave the same snapshot: the bit in UINTP and UINTSP, UINTM
0, UCON and UMCON as the reset left them. Only a non-zero UCON or UMCON in the restore line
points one way (a reset value that enables a source). With UCON and UMCON at 0 the two stay
undecided, and r20 cannot settle that; it would take a register read before the wrapper's
release, or a scope on the pads, and r20 has neither. r20 does decide the other two: `after the
clear ... UINTP 0` in the startup line rules out a source that sets UINTP under the mask, and a
line that still fires with UINTP 0 means no UINTP bit at all.

### 21.3 The fix (daily code path)

- **Sol's 20bc4ea51 (uart-b), cherry-picked unchanged as b5d559a5e** (author and trailer kept).
  It applies to the Exynos9810 UART only (`loses_context`):
  - `exynos9810_uart_suspend_noirq()` (`samsung_tty.c:2207`) saves ULCON, UBRDIV, DIVSLOT
    (UFRACVAL), UFCON, UMCON and UCON with both clocks on.
  - `exynos9810_uart_restore_context()` (:2235) runs from resume_noirq, after the wrapper and
    before any IRQ is delivered. Under UINTM 0xf it rewrites the registers that changed, in
    order with UCON last, and reads each one back. For a port that suspend shut down it clears
    UINTSP and UINTP. Then it writes the IRQ mask. One line, `UART resume restoring context
    (changed <mask>, UINTP=.. UINTSP=.. UINTM=.. -> ..)`, appears when anything differs.
  - `s3c64xx_serial_startup()` (:1288) clears UINTSP and UINTP again, under UINTM 0xf, right
    before request_irq.
  - The handler leaves an IRQ with neither RX nor TX pending unclaimed (IRQ_NONE, one `UART IRQ
    without RX/TX pending: UINTP=.. UINTSP=.. UINTM=..` line). A level that nothing can clear is
    then disabled by genirq (`nobody cared`, IRQ 80 off, about 0.25 s at r19's rate) instead of
    livelocking.

  **Checked against the r19 path: it closes it.** Any latch from the reset window is cleared
  under the mask in resume_noirq and again just before request_irq. The line settings are back
  before UCON restarts RX, so the error source has nothing left to report.
- **Follow-up 36828c28b (this arm)** closes three gaps around that commit:
  1. *A failed restore left a writable port with its clocks off.* `s3c24xx_serial_resume()`
     (:2311) returned before `uart_resume_port()`. The tty stayed suspended and kept its
     transmit buffer, so a write still reached `start_tx()` on a UART whose clocks were off.
     Now resume always resumes the port, and startup tries the restore once more. If the
     context is still not back, startup fails the port, and `uart_resume_port()` shuts it down:
     no IRQ, buffer freed, `-EIO` to the tty. The HAL's reopen retries. The restore's error is
     still returned (one `UART resume context readback failed` line per attempt, three at
     most per cycle).
  2. *A live (wake-enabled) tty kept stale latches.* After a context loss it keeps its RX/TX
     pending for the handler, but it also kept an ERROR or MODEM latch. Those two bits
     (`EXYNOS9810_UINT_UNSERVED`) are now cleared.
  3. *The unclaimed branch did not acknowledge anything.* It now acknowledges an ERROR or
     MODEM latch, so a one-off latch costs one unclaimed IRQ instead of the line. A level that
     comes straight back is still unclaimed on every entry, and genirq still disables it.
  4. The r20 diagnostic, below.
- **def1bf9f7 (Sol R4 LOW):** `samsung_pinctrl_resume()` (`pinctrl-samsung.c:1887`) prints the
  `output DAT still not read back` lines before the pclk enable. A failing clock no longer
  hides them or leaves their marks for a later cycle.
- **20.4, Sol R4 LOW:** the RC0 lines come before the resume_early warning, not after it.

### 21.4 What r20 must show

(Updated in 21.8: the deep TX drain and the IRQ storm guard of 21.6 and 21.7 are gone, and
their lines with them. 21.8 lists what r20 must show for the simplified fix.)

- Step 1 (s2idle): PASS as in r19. No new UART line: the r20 line is printed only in mem
  cycles, and Sol's restore line only when something differs.
- Step 2 (deep), new lines, once each:
  - At resume_noirq: `samsung-uart 10840000.serial: UART resume restoring context (changed
    <mask>, UINTP=<p> UINTSP=<s> UINTM=<m> -> 0xf)`. The mask has one bit per register, in the
    order ULCON, UBRDIV, DIVSLOT, UFCON, UMCON, UCON; a register whose saved value was 0 does
    not count. A non-zero mask is the direct proof that deep loses the UART's context. UINTP,
    UINTSP and UINTM are what the reset left, before the clear: **this names the latched bit**
    (ERROR 0x2, MODEM 0x8 or another; no bit is predicted, see 21.2 "Which source"; UINTM 0
    confirms the reset value).
  - At the resume's startup, before request_irq: `samsung-uart 10840000.serial: UART deep
    resume startup (slept 1): UINTP <p> UINTSP <s> UINTM 0xf UCON <c> ULCON <l> UFSTAT <f>
    UMSTAT <m>; after the clear, before request_irq: UINTP 0 UINTSP 0`. UCON and ULCON must
    equal the HAL's settings from before the suspend (ULCON 0x3 for 8N1), so the restore held.
    UINTP/UINTSP before the clear show anything that latched again after resume_noirq.
    **`after the clear ... UINTP 0` is required.** Anything else means a source latches again
    under the mask: a level this driver cannot clear, and the next item applies.
- No soft lockup, no sleep watch report, no `in flight:`. The watch's `deep cycle 2: ... failed
  0` summary, the plan's step 2 line and `trial plan: done` all appear.
- These should not appear; each is a finding even though the phone stays up:
  - `UART IRQ without RX/TX pending: UINTP=.. UINTSP=.. UINTM=..` names a source that came
    back.
  - `irq 80: nobody cared` or `Disabling IRQ #80` means the safety net fired. The phone stays
    up, but the BT UART is dead until the HAL reopens it.
  - `UART resume context readback failed` means the restore did not hold. The port then fails
    its startup with -EIO, and Bluetooth recovers only through the HAL's reopen.
- Bluetooth works after deep: `bluetooth_on=1`, manager ON, the HAL running, and no `hci0 ...
  timeout` or `command tx timeout` (the run sheet's count). A BT action after the return (scan
  or a paired device) is the proof that the line settings came back.
- Everything r19 showed fixed stays fixed (20.4): `GPIO pads restored before the CAL exit ...
  17 of 17 banks`; the RC0 pin line with WL_REG_ON `CON 0x1 DAT 1` and PERST# `CON 0x1 DAT 0`;
  RC0 link up after deep, with no `resume_noirq exynos9810-pcie ... FAILED`; no `irq 109:
  nobody cared`; the checked SWRESET route if anything still stalls.

### 21.5 Open items

- If r20 shows UINTP non-zero after the clear, or the `nobody cared` safety net fires, the
  level does not come from the UART's own latch. Look next at the USIv2 wrapper (its reset and
  CLKREQ/CLKSTOP in `exynos_usi_resume_noirq()`) and at the BT chip's RX/CTS pads after the
  retention release (PERIC1 `uart_bt_bus`).
- 4.9 drove nRTS high through a pinctrl state before suspend (`rts_control`) and re-reset the
  USI in its PM resume. 6.12 relies on set_mctrl(0) and AFC. Not needed for this fix; reconsider
  it if r20 shows RX errors latched with the restored line settings.
- (21.8) **TX bytes at deep entry.** A wake-enabled port's TX FIFO is not drained before deep
  (mainline behaviour); what it still holds at SYS_SLEEP is lost. The BT stack's own sleep
  handshake is expected to idle the line first. r20/r21 can measure it if it matters (HCI
  timeouts or retransmits right after a deep resume with the tty wake-enabled).
- (21.8) **A stuck source with sparse real work.** genirq disables a line only when more than
  99 900 of 100 000 entries are unclaimed, so a stuck RXD/TXD with a little real work behind it
  is not stopped by genirq. In trials the sleep watch and the soft lockup route (19.3, 19.7)
  catch it. No per-port guard on the daily path until hardware shows the case.

**Host tests** (all pass):
- `e9810-uart-resume-test.py`: Sol's, 5 cases. It now takes `EXYNOS9810_UINT_UNSERVED` from the
  driver.
- `e9810-uart-startup-test.py` (new): 7 cases on the real code (context save/restore, handler,
  r20 line, startup, resume) with a latching UINTP model, in which a set bit holds the line
  whatever UINTM says. The cases:
  - the r19 path, with an ERROR latch from the reset and a MODEM latch after resume_noirq: no
    line at request_irq, the r20 line exact, the context back;
  - the handler with ERROR, MODEM, nothing, RX+ERROR and TX;
  - a level that comes back (100 000 entries, all unclaimed);
  - restore failures through resume and startup (port failed, no IRQ, a later open works);
  - a baud clock failure;
  - a live tty (RX kept, ERROR/MODEM dropped);
  - the r20 line's gating (s2idle, an early return `slept 0`, an unopened port, an open in a
    deep cycle's window).

  12 targeted mutants, all caught.
- `e9810-pad-restore-test.sh`: 39 scenarios (1 new: resume_early's pclk fails with a mark left;
  the scenario fails on the old code).
- `e9810-sleep-test.sh`, `e9810-sleep-watch-test.sh` and `e9810-eint-test.sh` pass (no change in
  their code).

W=1 clean for `samsung_tty.o` and `pinctrl-samsung.o`. No DT change: the r18/r19 DTB stays.
Build (uart-a 36828c28b + def1bf9f7, `make O=/mnt/ssd/r13-sol-out ARCH=arm64 LLVM=-18 -j2
Image`, crownlte-int14.config 31502178 unchanged): Image
04eb93245e2883037252e4aa827a8cf1f81ccbe31016d7040ad68d5ae13f1e01 (33808392 bytes), vmlinux
aefb65c19a6293d3a7a204a249b3b632b48c0ebcde6c1d61a1072d63bf3e737e, System.map
cecb5d7e9b0e9d531be24de2b3f7c0cc8e2c42b95b16caa42e7eeb8d5f20e5f4. Build-only, not run, no review
yet.

### 21.6 Fix round 2 (Sol R5 on b9941d933: CHANGES, 2026-11-26)

Sol R5 found two HIGH and two MED faults around the UART fix, and one doc fault. All five are
fixed. The common thread: an Exynos9810 port must never be touched without its clocks and its
context, and it must never claim an interrupt it did no work for.

1. **HIGH FAULT: a stuck RXD/TXD was claimed forever.** If a UINTP bit survived startup's clear,
   startup still called request_irq. The handler claimed every entry with an RXD/TXD bit set,
   even with no FIFO work, so genirq could never stop a storm.
   - (a) `exynos9810_uart_clear_pending()` (`samsung_tty.c:1429`), called from
     `s3c64xx_serial_startup()` (:1463) before request_irq and before the DMA request. Under
     UINTM 0xf it clears UINTSP/UINTP up to three times and reads back UINTP and UINTM. Under
     the mask no source can set a UINTP bit again (21.2). A bit that survives, or a mask that
     does not read back, fails the port: `UART startup: UINTP <p> does not clear under UINTM
     <m>, port not started`, -EIO, **no request_irq**. On the resume path `uart_resume_port()`
     then shuts the port down, as for a failed restore; an open gets -EIO.
   - (b) The handler (:1039) claims an entry only if it did RX/TX work. A per-port counter,
     `irq_work`, is bumped under port->lock for each byte read from the RX FIFO, each byte or
     x_char written to the TX FIFO, a TX DMA start, and each TX stop (`s3c24xx_serial_stop_tx()`
     with TX on, which covers the TX-empty interrupt with nothing to send). If the counter did
     not move, the handler returns IRQ_NONE (:1093). A stuck RXD/TXD with nothing behind it is
     unclaimed on every entry, and genirq disables IRQ 80 after 100 000 entries (about 0.25 s
     at r19's rate).
     **Normal traffic stays far from the threshold** (genirq disables a line only when more
     than 99 900 of 100 000 entries are unclaimed, with no 100 ms gap). An RXD entry that finds the FIFO empty needs bytes that an earlier,
     claimed entry already read. A TXD entry with no work needs a TX stop or a TX hold (item 4)
     before it. The host test drives 320 000 entries of worst-case traffic through the real RX
     drain and TX paths: every RX burst is followed by an RX timeout entry whose bytes were
     already read, every TX burst ends in a TX-empty entry and a stale TXD after the mask, and
     start_tx runs with nothing queued. The result: at most 50 % unclaimed in every
     100 000-entry window, genirq never fires, no byte lost. The DMA RX path counts every entry
     as work (crownlte has no UART DMA).
2. **HIGH FAULT: register access without clocks.** Serial core ignores the pm callback's result
   and calls set_mctrl() right after pm ON (`serial_core.c:2510-2513`, also in configure_port
   and the proc file). A failed bus clock enable therefore led to unclocked register access
   before startup could reject the port. Now:
   - `exynos9810_uart_pm()` (:1601) checks both clock enables and records `pm_clocks_on` under
     port->lock. A failure logs `UART clocks failed to enable (<err>), port inactive`. OFF drops
     only the references ON took, so a failed ON cannot underflow a clock. A baud clock that
     failed at probe is taken here through `s3c24xx_serial_enable_baudclk()`.
   - `s3c24xx_serial_hw_ok()` (:227) is true when the pm clocks are held and no restore is
     pending or failed (`context_saved`). Every uart_ops callback that touches the UART checks
     it first and does nothing, or returns a safe value: tx_empty (TEMT; it now takes
     port->lock, because serial core calls it without), get_mctrl (CAR|DSR, CTS off), set_mctrl,
     break_ctl, start_tx, stop_tx and stop_rx (software state only), set_termios, shutdown
     (free_irq only), startup (-EIO, `UART startup without its clocks, port not started`). The
     poll hooks, the console write and the IRQ handler (IRQ_NONE) check it too. Other SoCs always
     pass. Both flags change only under port->lock. The restore now runs under port->lock and
     prints its lines after dropping it.
3. **MED FAULT: a wake-enabled tty with a failed restore.** `uart_resume_port()` returns early
   for such a tty (`serial_core.c:2467`), so it never reached startup's -EIO. Its resume retry
   also wrote registers without port->lock, after IRQ delivery had resumed. Now:
   - resume_noirq (:2712): if the restore fails for a live tty, its IRQ is disabled there,
     before IRQ delivery resumes (`irq_parked`).
   - `exynos9810_uart_resume()` (:2644) retries a pending restore with the IRQ disabled (it
     disables it here if resume_noirq did not) and under port->lock. Success enables the IRQ
     again. On failure every source is masked (the restore's failure path writes UINTM 0xf)
     and the IRQ stays disabled. `exynos9810_uart_fail_live()` (:2630) then sets TTY_IO_ERROR
     and hangs the tty up: `UART context not back after resume: tty hung up, -EIO until
     reopened`. The hangup shuts the port down, and its free_irq ends the disable. The HAL's
     reopen retries the restore in startup, as for a port that suspend shut down.
4. *(Removed in 21.8: the deep TX park/drain is gone, mainline behaviour, open item in 21.5.)*
   **MED NORMAL: a wake-enabled tty lost its TX FIFO in deep.** `uart_suspend_port()` returns
   before its drain for a wake-enabled tty (`serial_core.c:2387`), and SYS_SLEEP resets the
   UART. `exynos9810_uart_park_tx()` (:2457) runs from `s3c24xx_serial_suspend()`, in mem cycles
   only and only for a live tty. Under port->lock it sets `tx_parked` and stops TX: the TX IRQ
   is masked, and the transmit buffer keeps the rest. It then waits for the FIFO and the
   shifter to empty, bounded by `uart_fifo_timeout()` (the FIFO's time at the current baud rate
   plus 20 ms). If they do not empty (the BT chip holding CTS off), it logs `UART TX FIFO not
   empty before deep suspend (UFSTAT <u>): those bytes are lost` and suspend goes on. While TX
   is parked, start_tx and the TX path write nothing, a stale TXD entry included. The resume
   clears the hold and restarts TX if the buffer or an x_char has data. s2idle keeps the UART's
   state, so nothing is parked then.
5. **Doc:** 21.2 no longer calls ERROR the likely bit. With the assumed reset values no source
   can latch in the reset window, so the latching source is unknown. 21.2 lists the candidates
   (other reset values, a pulse from the reset or the pad release, a UINTP set under the mask,
   no UINTP bit at all), and the r20 lines decide.

**What r20 must show, in addition to 21.4.** None of these lines appear in a healthy run. Each
one is a finding, and the phone stays up:
- `UART startup: UINTP .. does not clear under UINTM ..` (item 1a). BT fails with -EIO and
  recovers only through the HAL's reopen.
- `UART clocks failed to enable`, `UART resume: clocks failed to enable` or `UART startup
  without its clocks` (item 2).
- `UART context not back after resume: tty hung up` (item 3, a wake-enabled tty only).
- `UART TX not empty before deep suspend (UFSTAT .. UTRSTAT ..)` (item 4; BT bytes lost; the
  text since fix round 3, 21.7). *Removed in 21.8: this line no longer exists.*
- `irq 80: nobody cared` now also covers a stuck RXD or TXD (item 1b).

Userspace decides whether the BT tty is wake-enabled (`power/wakeup` of ttySAC1). r19 took the
non-wake path. Items 3 and 4 apply only to a wake-enabled tty.

**Host tests** (all pass):
- `e9810-uart-ops-test.py` (new, 14 cases). It runs the real uart_ops callbacks, the handler
  with the real RX drain and TX paths, startup, the pm callback, set_termios's guard and the
  sleep callbacks. The model covers the FIFOs, a UINTP that latches only unmasked sources and
  clears on a write of 1, the two clocks, port->lock (every restore write is checked under
  it), the IRQ's depth and request/free, serial core's suspend/resume/open/hangup order, and
  genirq's detector without its 100 ms reset (the worst case). The cases:
  - worst-case normal traffic (item 1b above);
  - a stuck RXD; a stuck TXD with TX on and nothing to send; RXD with bytes, always claimed;
  - startup with a bit that does not clear (RXD, TXD, ERROR, MODEM), with a lost mask, and
    with a bit that clears;
  - the guards: before the first pm ON, after a failed pclk or baud clock ON, with a restore
    pending; serial core's resume with a failing pm ON, then the reopen; a baud clock that
    failed at probe;
  - a live tty whose restore fails in resume_noirq and resume: IRQ disabled first, locked
    retry, hangup, shutdown, reopen;
  - the same with a successful retry: IRQ back, the wake RX served;
  - clock failures for a live tty;
  - the deep TX drain: FIFO emptied, buffer kept, parked TX writes nothing, all 1000 bytes
    sent after the resume;
  - CTS held: bounded wait, one line;
  - s2idle and a port shut down at suspend: nothing parked;
  - a retry in resume when resume_noirq did not run;
  - a lost mask write on a live tty: every source masked.

  38 targeted mutants of the new code, all caught.
- `e9810-uart-startup-test.py`: 7 cases, extraction updated (the stub RX/TX paths now count
  work). `e9810-uart-resume-test.py`: 5 cases, extraction updated, the clock failure's new line
  counted.
- `e9810-pad-restore-test.sh` (39 scenarios), `e9810-sleep-test.sh`, `e9810-sleep-watch-test.sh`
  and `e9810-eint-test.sh` pass (no change in their code).

W=1 clean for `samsung_tty.o`. No DT change. Build (`make O=/mnt/ssd/r13-sol-out ARCH=arm64
LLVM=-18 -j2 Image`, crownlte-int14.config 31502178 unchanged): Image
2f5ace01a10864b0c9b908b3a85da8cd5d9a602bac906c3aae5b359ab6ff492a (33808392 bytes), vmlinux
7cfefa7d8a9645a090fcc36139f5bb4242b4d7fc0841af9080d43cf2857ac996, System.map
b43d339702a692b90bd50cb93a2713c361f7017bece3edd93614dd61ad728a7b. Build-only, not run, no review
yet.

### 21.7 Fix round 3 (Sol R6 on 828f37b6e: CHANGES, 2026-11-26)

Sol R6 found three NORMAL items, two FAULT items and one doc item. All six are fixed.
Line numbers refer to `drivers/tty/serial/samsung_tty.c` after this round.

1. **HIGH NORMAL: a print under port->lock.** When CTS held TX past the deep drain's deadline,
   `exynos9810_uart_park_tx()` (:2662) printed with port->lock held. A serial console on the
   same port takes that lock to print, so this could deadlock. The registers are now read under
   the lock and printed after it is dropped (:2690). Every print in this driver's uart-a code
   was checked for the same pattern. The restore, startup, pm and set_termios lines and the new
   storm line all print after the lock is dropped. The handler's `dev_warn_once()` runs without
   it. The ops test now fails any message printed with the lock held.
2. **MED NORMAL: the drain cut the last frame.** The drain waited for the TX FIFO to empty,
   not the shift register, so a deep cycle cut the last frame. On an Exynos9810 port,
   `s3c24xx_serial_tx_empty()` (:1267) now reports empty only when the FIFO is empty and
   UTRSTAT TXE (FIFO and shift register) is set (:1287). This also corrects what serial core's
   `uart_wait_until_sent()` sees. The bound is unchanged: one more frame fits in the 20 ms
   slack. The line is now `UART TX not empty before deep suspend (UFSTAT <u> UTRSTAT <t>):
   those bytes are lost`. The host model has a shift register, so an empty FIFO no longer means
   an empty transmitter.
3. **MED NORMAL: a no_console_suspend console went quiet in s2idle.** A saved context blocked
   every register access from the noirq save to the restore, including s2idle, where nothing
   is lost and the clocks stay on. `exynos9810_uart_context_lost()` (:219) now blocks only when
   all three hold: a context is saved, the target is mem, and `exynos9810_sleep_deep_slept()`
   says this cycle went through SYS_SLEEP. The sleep driver clears that flag at every cycle's
   .begin, s2idle included, since this platform has no s2idle_ops. The mem target also guards
   a stale flag. Before .enter, in s2idle, after an early return or refusal, and after the
   restore, the console prints as it always did. From SYS_SLEEP to the restore it touches
   nothing. `s3c24xx_serial_hw_ok()` (:242) = clocks held, the port not failed, the context
   not lost.
4. *(Removed in 21.8: the rate guard is gone; the residual is an open item in 21.5. The RX
   bullet below is corrected there too.)*
   **HIGH FAULT: a stuck RXD with a little real work outran genirq.** A stuck RXD with one byte
   of work per 1000 entries stays at genirq's 99 900-of-100 000 threshold forever. A per-port
   rate guard (:1115-1162, called first in the handler at :1178) counts the handler's entries
   in one-second windows. The limit comes from the line's frame rate (`port->frame_time` from
   set_termios) and the FIFO triggers, as the most that real traffic can cause:
   - RX: an entry with work needs the RX trigger level (UFCON RX code 3 after startup) or an RX
     timeout (a byte, then idle frames). *Corrected in 21.8:* code 3 is `S5PV210_UFCON_RXTRIG16`,
     16 bytes, in both trees' `serial_s3c.h` (6.12 and 4.9), not "at least 8 bytes in every
     Exynos table". The 8-frame minimum for the RX timeout (the UM's 8 x (N+1) with N = 0) is not
     verified for the 9810's UART. Both only matter if a rate guard comes back.
   - TX: a refill needs the FIFO drained to the TX trigger (code 1: at most 32 of 256 bytes,
     counted as 128 frames).
   - Each of these entries may be followed by one stale entry.

   That gives at most fps/4 + fps/64 entries per second. The limit is twice that,
   **fps/2 + fps/32 + 1000**, plus two per TX start in the window (`tx_starts`, counted in
   start_tx: one-byte writes cause an entry and a stale entry each, which no frame rate
   bounds). At the BT HAL's 3 Mbaud 8N1, the port's maximum (set_termios caps it at 3 000 000),
   the frame rate is 299 941/s and **the limit is 160 343 entries/s**. With 7-bit frames at
   3 Mbaud it is 228 677. If a window sees a baud rate change, the higher rate's limit counts.
   Above the limit the port fails (:1134): every source masked and cleared, the IRQ disabled
   (`irq_parked`), then after the lock `UART IRQ storm: <n> entries within 1 s, limit <l>
   (UINTP <p>): every source masked, IRQ off, tty hung up, -EIO until reopened`, and the tty
   gets TTY_IO_ERROR and a hangup, as for a live tty whose restore failed. A stuck level runs
   at the CPU's speed (r19: about 440 000/s) and is stopped within two windows. **Residual:**
   a storm below the limit is not stopped. It costs at most the limit's entries per second on
   one CPU (about 160 000/s at 3 Mbaud), and the test pins this.
5. **MED FAULT: a failed port re-saved and reopened with UFCON wrong.** A second suspend after
   a failed restore saved the reset registers as the context, so a later open could succeed
   with UFCON at its reset value. A port now has a sticky `failed` state. It is set by a
   restore that does not read back or whose clocks fail (:2766, :2831), by a set_termios that
   does not read back, and by the storm guard. The state is cleared only by a successful
   restore or a successful reinit. While it is set:
   - `s3c24xx_serial_hw_ok()` is false;
   - suspend_noirq saves nothing (:2733);
   - the next startup does not trust the old context: `exynos9810_uart_reinit()` (:1609,
     called at :1661) writes UCON and UFCON from the driver's defaults as probe does (both
     FIFOs reset), reads them back, and drops any saved context. If they do not read back:
     `UART reinit: UCON .. UFCON .. do not read back (..), port not started`, -EIO.
   Startup then sets the FIFO trigger, and serial core's set_termios sets the line.
   set_termios now reads ULCON, UBRDIV, DIVSLOT and UMCON's AFC bit back. A mismatch fails the
   port (:2149): `UART line setup does not read back (ULCON .. UBRDIV ..): port failed, tty hung
   up, -EIO until reopened`. Startup no longer retries the old context. The resume path's
   retry within the same cycle stays. A failed restore of a port that suspend shut down
   therefore now recovers at the resume's own startup, through the reinit, and the restore's
   error is still returned.
6. **Doc:** 21.2 now says the r20 snapshots cannot tell a non-zero UINTP reset value from a
   pulse at the reset or the wrapper's release, and what r20 does decide.

**What r20 must show, in addition to 21.4 and 21.6.** None of these lines appear in a healthy
run:
- `UART IRQ storm: ...` (item 4). BT is down until the HAL reopens it. *Removed in 21.8: this
  line no longer exists.*
- `UART line setup does not read back` or `UART reinit: ... do not read back` (item 5).
- `UART reinitialised after a failure` is expected only after one of the failure lines.

**Host tests** (all pass):
- `e9810-uart-ops-test.py`: 20 cases, 6 of them new. The model adds the shift register, a
  console port (no_console_suspend) and the real console write, set_termios on the real path,
  the real resetport, frame-accurate time, and a check that nothing prints with port->lock
  held. The new cases:
  - tx_empty waits for the shift register;
  - the console across s2idle and deep: it prints between the save and the restore in s2idle,
    and before .enter; from SYS_SLEEP to the restore it touches no register;
  - real traffic at 3 Mbaud 8N1 for 2.5 s: about 80 000 entries/s worst case, never tripped;
    one-byte writes at line rate (600 000 entries/s) not tripped; a switch from 115 200 to
    3 Mbaud within a window, not tripped;
  - a stuck RXD with a byte per 1000 entries at 400 000/s, started 650 ms into a window:
    genirq never fires (99 900 unclaimed per 100 000); the guard stops it about 0.75 s after
    it starts (the first window ends under the limit, the next trips after about 0.4 s); the port fails as described; the reopen works;
  - a storm at 150 000/s is not stopped (the residual);
  - set_termios with a lost UBRDIV write: the port fails, and the reopen works.

  Case 7 (a live tty's failed restore) now reopens through the reinit and set_termios.
- `e9810-uart-startup-test.py`: 9 cases. Case 4 now covers the resume's startup reinit. Two
  cases are new: 4b, Sol's scenario (reinit fails, a second deep cycle saves and restores
  nothing, the reopen gets UFCON right) and 8, the context gate over s2idle, mem before and
  after SYS_SLEEP, a stale flag in s2idle, and a failed port.
- `e9810-uart-resume-test.py`: 6 cases. The failure flag is checked on every restore outcome,
  and a failed port saves nothing.
- 25 targeted mutants of this round's code (each fix reverted or weakened, the limit lowered
  4x, the TX start credit removed, the window frozen at its first limit, and so on): all
  caught.
- `e9810-pad-restore-test.sh` (39 scenarios), `e9810-sleep-test.sh`,
  `e9810-sleep-watch-test.sh` and `e9810-eint-test.sh` pass (their code is unchanged).

W=1 is clean for `samsung_tty.o`. No DT change. Build (`make O=/mnt/ssd/r13-sol-out ARCH=arm64
LLVM=-18 -j2 Image`, crownlte-int14.config 31502178 unchanged): Image
c0e394242b7fe2e76539d1974893ab2582010740233b7ce11cb11c63a02b11ce (33808392 bytes), vmlinux
c82329f8d6828cb6187a87420519c3d3c67949b2b8a9d8d98268b9e1924b288b, System.map
f21e3aa9be08f43b2eb86d720b3a4e128f56499a7c00532c0812809c14b1b5ce. Build-only, not run, no review
yet.

### 21.8 Simplified (lead decision after Sol R7 on 897bc98cb, 2026-11-26)

**Why.** Rounds 2 and 3 added a TX park/drain before deep (21.6 item 4, 21.7 items 1-2) and a
per-port IRQ rate guard (21.7 item 4). Most of Sol R7's findings were inside those two
additions: a console flush spinning under CTS, bytes held by CTS, a console refilling the FIFO
after the drain, a rate budget that a custom divisor breaks, and storms under the limit. The
r19 bug needs neither. The lead's decision: remove both and keep a small, mainline-shaped fix.
Real hardware (r20) decides what else is needed. Line numbers below refer to
`drivers/tty/serial/samsung_tty.c` at 7e26b11e5.

**Removed** (7e26b11e5):
- `exynos9810_uart_park_tx()` and everything only it used: `tx_parked`, the holds in start_tx
  and the TX path, and the resume's TX restart. `s3c24xx_serial_suspend()` (:2601) is mainline
  again. A wake-enabled port behaves as mainline at suspend: its TX FIFO is not drained, and
  what it still holds at SYS_SLEEP can be lost. The transmit buffer keeps the rest. The
  restore unmasks TX again for a tty with TX on, so the rest goes out after the resume. The BT
  stack's own sleep handshake is expected to idle the line before the suspend (open item in 21.5).
- The rate guard: the entry windows, `tx_starts`, the limit and the storm failure, and the
  handler's first call to it. A stuck source with sparse real work is not stopped by genirq. In
  trials the sleep watch and the soft lockup route cover it (open item in 21.5).

**Kept:** Sol's 20bc4ea51 (as b5d559a5e: context restored and verified before IRQ delivery,
stale latches of shut-down ports cleared); the clear before request_irq with -EIO when a bit
will not clear; the handler acking ERROR/MODEM and returning IRQ_NONE for an entry with no work
(:1068, the genirq backstop); the `hw_ok` clock/context gate, with the context lost only after
a real SYS_SLEEP cycle; the wake-enabled locked retry and hangup on failure; no re-save of a
failed port; no print under port->lock; tx_empty with TXE (:1166, now for serial core's own
drain); the r20 register line.

**Fixed:**
1. **MED FAULT (Sol R7, samsung_tty.c:1623, :1705, :1707 at 897bc98cb): the reopen checked the
   defaults, then wrote the final values unchecked.** `exynos9810_uart_reinit()` (:1508) reads
   back the default UCON and UFCON. Startup then wrote the final UFCON (the RX trigger), UCON
   (`enable_rx_pio()`) and the RX unmask without reading them. A lost write there left an open
   port with a wrong FIFO trigger, RX mode or a masked RX. `exynos9810_uart_startup_readback()`
   (:1554, called at the end of startup, :1661) now reads all three back on every Exynos9810
   startup. It checks UFCON without the self-clearing FIFO reset bits, UCON's RX mode, empty-
   interrupt, DMA-suspend and timeout-enable bits, and UINTM's RX bit. UCON's RX timeout interval
   (bits 15:12) is not checked: 4.9 never wrote it, and nobody has verified that it is writable
   on this SoC. A mismatch masks and clears every source under port->lock and frees the IRQ (and
   the DMA, which crownlte does not use). It then prints after the lock:
   `UART startup: UFCON <u> UCON <c> UINTM <m> do not read back (UFCON written <w>), port not
   started`, and returns -EIO with the port failed. The next startup reinitialises it. On the
   resume path `uart_resume_port()` shuts the port down as for any failed startup.
2. **LOW (Sol R7, sleep-1.md:2337):** 21.7 item 4 said RX code 3 is "at least 8 bytes in every
   Exynos table". It is `S5PV210_UFCON_RXTRIG16`, 16 bytes, in both trees' headers. The 8-frame
   RX timeout minimum is not verified for the 9810. Both are corrected in place, and they only
   matter if a rate guard comes back.

**What r20 must show** (this replaces the additions in 21.6 and 21.7):
- Everything in 21.4: step 1 PASS; at deep, the restore line and the startup line, with
  `after the clear ... UINTP 0`; no soft lockup, no sleep watch report, no `in flight:`; BT
  works after deep; everything r19 showed fixed stays fixed.
- The startup line's UCON is the restored value of the previous open. Bits 15:12 read as 0xf
  show that the RX timeout interval is writable. If they read 0, the RX timeout runs at interval
  0, as on 4.9. That is not a fault, and the new check does not depend on it.
- None of these lines in a healthy run (each is a finding; the phone stays up): `UART IRQ
  without RX/TX pending`, `irq 80: nobody cared` / `Disabling IRQ #80`, `UART resume context
  readback failed`, `UART startup: UINTP .. does not clear under UINTM ..`, `UART clocks failed
  to enable`, `UART resume: clocks failed to enable`, `UART startup without its clocks`,
  `UART context not back after resume: tty hung up`, `UART line setup does not read back`,
  `UART reinit: .. do not read back`, and the new `UART startup: UFCON .. UCON .. UINTM .. do
  not read back`. `UART reinitialised after a failure` follows only one of those.
- These lines can no longer appear: `UART TX not empty before deep suspend` and `UART IRQ storm`.
- If the BT tty is wake-enabled (`power/wakeup` of ttySAC1; r19 took the non-wake path), HCI
  timeouts right after a deep resume point at the TX residual (21.5). A soft lockup with IRQ 80
  on top of the watch's IRQ list and no `nobody cared` points at the sparse-work stuck source
  (21.5). The trial watch catches that, and its report names the IRQ.

**Host tests** (all pass):
- `e9810-uart-ops-test.py`: 16 cases. Removed: the deep TX drain, CTS held and the s2idle/park
  cases (old 10-12), and the three rate guard cases (old 17-19). Added:
  - a wake-enabled tty with TX in flight across deep, as mainline: the 256 FIFO bytes are lost,
    the 744 left in the buffer go out after the resume, and nothing stalls;
  - the startup read-back: a lost UFCON, UCON or UINTM (RX unmask) write fails the open with
    -EIO, every source masked, the IRQ freed and the tty not initialised; the reopen goes
    through the reinit and receives. A reopen whose own final UFCON write is lost fails too
    (Sol's scenario), and the next one works.

  The model's lost write can now let earlier writes to the same register land. The console case
  no longer expects a drained FIFO at deep suspend.
- `e9810-uart-startup-test.py`: 9 cases. It now uses the real `enable_rx_pio()`, because
  startup checks UCON; extraction updated.
- `e9810-uart-resume-test.py`: 6 cases, unchanged.
- 8 targeted mutants of the read-back (always ok, each of the three checks dropped, no
  free_irq, no fail, RX left enabled, not called): all caught.
- `e9810-pad-restore-test.sh` (39 scenarios), `e9810-sleep-test.sh`,
  `e9810-sleep-watch-test.sh` and `e9810-eint-test.sh` pass (their code is unchanged).

Code and tests net: 160 lines added, 433 removed (samsung_tty.c +59/-168). W=1 is clean for
`samsung_tty.o`. No DT change. Build (`make O=/mnt/ssd/r13-sol-out ARCH=arm64 LLVM=-18 -j2
Image`, crownlte-int14.config 31502178 unchanged): Image
eb45c870709f6719592568f42cde4ef111eb09bb5ff4cdd178a901388e79de5e (33808392 bytes), vmlinux
e25a262688314ed44795e1ea9f57532612249b23ff2e487caa7a8e488474c67c, System.map
d7f1e0faba13a28296bac8719361dbdfd4c2222599f5624fb64bed0deaa1d52d. Build-only, not run, no review
yet.

## 22. r20: the codec held in reset over SYS_SLEEP, and IRQ 109 (2026-11-26)

### 22.1 What r20 showed

r20 ran uart-a 7e26b11e5 (Image eb45c870, DTB 24471cfc). Evidence (PC, read-only):
`tools\trial-romram-20261104\int16-sleepu-r20-run-20261126-144748\` (`run-sheet-evidence.txt`,
`serial-ready.bin`). Step 1 (s2idle 15 s): PASS, RTC wake. The BT UART is quiet, RC0 links up
after deep, and the pad restore covers `17 of 17 banks`. Step 2 (deep) ran twice:

- **Try 1.** `Disabling non-boot CPUs` 202.075 s, `Enabling non-boot CPUs` 202.123 s, `deep
  cycle: slept psci=0 cal=0 WAKEUP_STAT=0x80000000/0x8 EINT_PEND=0x0 0x20 0x0 0x0
  0x60c=0x37eb7e39 0 ms`, `sleep: wakeup: WAKEUP_STAT bit 31 (SPI -1, no Linux IRQ)`. WAKEUP_STAT
  bit 0 (EINT) is clear, and the codec's EINT (gpa2-2, EINT_PEND word 2 bit 2) is not pending.
  The one pending EINT is gpa1-5 (SD card detect), which is masked in 0x60c. So the codec did
  **not** end this sleep. Bit 31 did, and nothing in this port or in 4.9 maps it (4.9
  `wakeup_stat_irqno` has 0 at bit 31). Then `PM: pm_system_irq_wakeup: 109 triggered madera
  IRQ` (printed at 202.284 s by `pm_print_wakeup_irq()`, after the event). IRQ 109 was the first
  wake-armed IRQ to fire after the CAL exit and before the end of resume_noirq. The trial plan
  line reports it as `wake irq 109 madera IRQ`.
- `irq 109: nobody cared` and `Disabling IRQ #109` at 219.85 s, 17.4 s after the resume (~1626
  entries/s on CPU0).
- **Try 2.** `WAKEUP_STAT=0x80000001/0x8 EINT_PEND=0x0 0x20 0x4 0x0`, 0 ms: the codec line (gpa2-2,
  level low, wake bit 18 clear in 0x60c) was still asserted at entry, so the PMU woke at once
  through the EINT. `Resume caused by IRQ 109`. Both cycles thawed 8 of 8; watch `failed 0`.
- Both cycles: `GPIO pads restored before the CAL exit ...: 17 of 17 banks ..., 15 retries, 5 banks
  with output DAT not read back`, then `GPIO outputs' DAT after the pad retention release: 0 of 5
  banks still not read back`.
- DCVDD (LDO34) is on from 22.02 s for the rest of the boot (`codec rail update ... 0x6b 0x28 ->
  0xe8`, no later off): the card holds the codec runtime-active. LDO33 reads 0xec.

### 22.2 Root cause: gpg1-0 has no power-down state, so SYS_SLEEP resets the codec

- **The pin.** The codec's RESET is gpg1-0 (PERIC0, `reset-gpios`, active low; the madera core
  drives it high). In the r20 DTB it belongs to no pin group (`exynos9810-crownlte-romram-audio-
  a3.dtsi`: "no pinctrl"). Nothing sets its CON_PDN, which is the pad state that the SoC applies
  in the power-down mode and that the retention then latches (20.1). 4.9 sets it:
  `codec-reset { samsung,pins = "gpg1-0"; samsung,pin-function = <1>; samsung,pin-pud = <0>;
  samsung,pin-con-pdn = <3>; samsung,pin-pud-pdn = <0>; }` (K49
  `exynos9810-crownlte_eur_open_26.dts:2319-2327`, used by `cs47l93@0` `pinctrl-0 = <220 221
  222>`). 3 = previous state: the codec stays out of reset over the sleep. The same file gives
  WL_REG_ON, PERST#, BT_WAKE and GPS the same state, and this tree already ports those
  (`romram-wifi.dtsi`, `-bt.dtsi`, ...). The codec reset is the one 4.9 PDN entry on a driven
  output that is missing.
- **What the codec sees.** At SYS_SLEEP entry the pad takes its CON_PDN state instead of
  "previous", so the line no longer holds high. The CS47L93 resets. When the CAL exit releases
  the retention, the restored CON/DAT drive the line high again and the codec boots with every
  register at its default. The madera core says what happens next: "BOOT_DONE defaults to
  unmasked on boot so we must ack it" (`drivers/mfd/madera-core.c:245`). Nothing acks it here.
  The card holds the codec runtime-active, so no `madera_runtime_resume()` and no
  `madera_wait_for_boot()` run, and the regmap cache still holds the old masks. BOOT_DONE is in
  bank 1 (IRQ1_STATUS_1/IRQ1_MASK_1), and the madera regmap-irq chip starts at bank 2
  (`irq-madera.c`: `status_base = MADERA_IRQ1_STATUS_2`, `mask_base = MADERA_IRQ1_MASK_2`), so
  its handler never reads or acks BOOT_DONE: only `madera_wait_for_boot()` does. The thread finds
  nothing pending in its own banks and returns IRQ_NONE. The pin stays low (level low, `IRQ_POL`
  default): genirq counts 100 000 unhandled entries, prints `nobody cared` and disables IRQ 109
  for the boot. Jack detection and every other codec IRQ are dead from then on, the codec's live
  registers (32 kHz clock, GPIO/AIF functions, micbias, accessory detection) no longer match
  the cache, and the next deep sleep wakes at once on the stuck EINT (try 2).
- **Why s2idle is clean.** No power-down mode and no retention, so the pad keeps its output.
- **Why r19 had no `nobody cared`.** r19 recorded the same `pm_system_irq_wakeup: 109` after
  deep. CPU0 was then livelocked by the BT UART until the panic 24 s later (21.1), and the
  threaded handler never ran 100 000 times. r18's `nobody cared` was blamed on the release
  window (20.1 item 2). The section 20 restore closed that window but not the in-sleep state.
- **The `5 banks with output DAT not read back` line fits.** While the pads are latched, an
  output's DAT reads back the pad, which holds the power-down level. An output whose CON_PDN is
  not "previous" therefore reads back differently until the release, which is what r20 logged
  twice, with all 5 banks reading back after the release. The line does not name the banks.
  gpg1 is one of them by inference: gpg1-0 is high in normal mode and has no PDN entry. This
  link is not measured, and r21 settles it (22.5).

Ruled out:
- **The codec rails.** LDO33 (AVDD/DBVDD/CPVDD1) is 0xec and LDO34 (DCVDD/CPVDD2) 0xe8: mode bits
  7:6 = 11 (on in every mode), the same in sleep. 4.9 used the same mode. Its `s2mps18.c:1183`
  sets each regulator's `opmode` to its `enable_mask` (0xc0), and its LDO34 node
  (`:9107-9115`) has no initial-mode and no suspend state; LDO33 has `regulator-initial-mode =
  <3>` (on). No PMIC regulator suspend state changes here.
- **The IRQ polarity and the EINT.** 6.12 uses gpa2-2 level low with no pull, and `irq-madera`
  keeps the chip default (IRQ_POL, active low). 4.9 had `interrupts = <2 0 0>` (type none ->
  `irq-madera` uses IRQF_TRIGGER_LOW) with the same pin config. Its `codec-irq` CON_PDN has no
  field on 6.12 (ALIVE banks; `crownlte-clocks.dtsi` notes this). Level low is the right wake
  type for this chip: the stuck level is the symptom, not the cause.
- **The madera driver's system PM.** `irq-madera.c` suspend/resume (disable_irq, re-enable in
  noirq) is the same in K49 and 6.12, and neither madera core has a system-sleep hook. 4.9 never
  resynced after a deep sleep. It did not need to, because the reset pin held.
- **The release window.** Since section 20, every PERIC0 register, gpg1-0 included, is written
  before the release. The power-down state is what the release-time restore does not cover.

### 22.3 Fix (madera-a)

`exynos9810-crownlte-romram-audio-a3.dtsi` (included by every DTB that has the codec: int7-audio,
int8 and everything built on int8, sleepu included) gives gpg1-0 the 4.9 power-down state, as a
PERIC0 pinctrl hog:

```
&{/soc@0/pinctrl@10430000} {
	pinctrl-names = "default";
	pinctrl-0 = <&codec_reset_pdn>;
	codec_reset_pdn: codec-reset-pdn-pins {
		samsung,pins = "gpg1-0";
		samsung,pin-con-pdn = <3>;	/* previous state */
		samsung,pin-pud-pdn = <0>;
	};
	...
```

- Only CON_PDN and PUD_PDN. No function, pull or level: CON/DAT/PUD stay with the madera core's
  `reset-gpios`, as before. In normal mode nothing changes, s2idle included.
- **A hog, not the codec node (where 4.9 had it).** The madera pinctrl child shares the codec's
  of_node (`device_set_node()`, `pinctrl-madera-core.c:1010`), so the codec node's `pinctrl-0`
  is claimed as that child's hogs. `create_pinctrl()` (`drivers/pinctrl/core.c:1090`) skips hog
  maps served by another controller, so a PERIC0 group there would be dropped without a
  message. A controller hog that sets a
  power-down state is the mainline pattern for Samsung boards (`exynos4412-midas.dtsi:1046`
  `pinctrl-0 = <&sleep0>`). No other DT in this tree sets `pinctrl-0` on pinctrl@10430000.
- The section 20 snapshot saves CON_PDN at `.enter` and writes it back before the release, so
  the value survives each cycle.
- No driver resync. With the reset held, the codec keeps its state, as on 4.9. The brief's
  "resync if it loses power by design" does not apply: it loses nothing by design.
- **No DT change to any PMIC regulator suspend state. No PMIC write.**

Audit of the sleepu DTB's GPIO consumers on the PERIC/FSYS/CHUB controllers (`*-gpios`):
codec reset, WL_REG_ON, BT_WAKE, GPS, PERST# and the sensor hub's req/resp lines now all have a
power-down state. Two chip selects have none: gpp0-7 (codec SPI CS) and gph0-3 (sensor hub).
4.9 had none on the codec CS either (`spi2-cs`, `:1988`), and a CS that drops while SCK is idle
is not a transfer. Both left as they are (open item 22.6).

### 22.4 r21 diagnostic line

`star-a5.c` `a5_deep_irq_line()`: one line per resume from a deep suspend that reached
SYS_SLEEP (`pm_suspend_target_state == PM_SUSPEND_MEM` and `exynos9810_sleep_deep_slept()`: an
aborted mem suspend also resumes with PM_SUSPEND_MEM and prints nothing), from the card's first
post-resume service check (freezable workqueue, all devices resumed). It does reads only:

`audio A5: codec IRQ after the deep sleep: IRQ1_STATUS_1 <s> (<ret>) BOOT_DONE <clear | set:
codec reset in the sleep | unread>; driver's IRQ1_MASK_1 <m> (<ret>) IRQ1_CTRL <c> (<ret>,
active low|high|unread); irq <n> <enabled|disabled|unmapped>`

IRQ1_STATUS_1 is volatile, so it is read from the chip. MASK_1 and CTRL come from the regmap
cache: what the driver believes (no driver writes MASK_1, so it is the default 0x1200, BOOT_DONE
unmasked; CTRL is the default 0x4400, IRQ_POL set, unless irq-madera switched it). BOOT_DONE
(0x80) set means that the codec was reset after its last boot ack: only `madera_wait_for_boot()`
acks it (the IRQ chip does not cover bank 1, 22.2), and it does not run while the card holds the
codec. A failed read prints its error and `unread`. The line is skipped while the card is
quarantined or does not hold the codec. A codec unbind cannot race the reads: the card's remove
callback (`a5_card_remove()`) drains the check before madera frees its regmaps, and the check is
only queued while the card is instantiated.

### 22.5 What r21 must show

- Every deep cycle that slept: `codec IRQ after the deep sleep: IRQ1_STATUS_1 ... BOOT_DONE
  clear ... irq 109 enabled`. No `irq 109: nobody cared` and no `Disabling IRQ #109`. No
  `wake irq 109 madera IRQ` unless the codec really raised an event (jack, button).
- The pad line: `5 banks with output DAT not read back` should become 4 (gpg1 no longer
  differs while latched). If it stays at 5 with BOOT_DONE clear, gpg1 was never one of them and
  the count is about other outputs. If BOOT_DONE is still set, the codec is reset by something
  else. In that case read gpg1's CON_PDN (pinctrl debugfs `pinconf-pins` or a register dump)
  and check whether the hog applied (`samsung-pinctrl 10430000.pinctrl` probe with no map error).
- `WAKEUP_STAT bit 31` again with 0 ms means the immediate return is **not** the codec's doing
  (22.6). Try 2 then wakes at once only if bit 31 repeats, not through the EINT.
- After deep, jack detection still works (plug and unplug a headset if the run allows) and
  audio opens work. Everything r20 showed fixed stays fixed (BT UART, RC0, pads 17/17, thaw 8/8).

### 22.6 Open items

- **WAKEUP_STAT bit 31.** It ended try 1 at once (0 ms), with no EINT and no mapped SPI. It is
  not explained, and this fix does not address it. If r21 shows it again with the codec clean,
  it is the next item (4.9 PMU documentation for WAKEUP_STAT[31] and the CAL's sleep-entry
  abort conditions).
- The `5 banks with output DAT not read back` line does not name the banks. If r21's count
  stays above 0, those outputs also change level over SYS_SLEEP. Naming them (bank:pins) in that
  line is the next diagnostic, and their 4.9 PDN entries are the next fix.
- Two SPI chip selects without a power-down state (gpp0-7, gph0-3); 4.9 has none on the codec CS.
- No recovery if the codec is reset behind the driver for another reason (brown-out, ESD). As
  in mainline, IRQ 109 is then disabled for the boot. Not added: no known cause once the reset
  pin holds.

Build: W=1 is clean for `star-a5.o`. The DT is checked by decompiling the DTB: beyond phandle
renumbering it adds only the hog and the group. Image (`make O=/mnt/ssd/r13-sol-out ARCH=arm64
LLVM=-18 -j2 Image`, config unchanged from r20's ko dir):
`06444c17443f0b508d3fd9cb33630eae4c8b351038dd01234d4afdfdc3f4cbd1` (33808392 bytes), vmlinux
`a97576e8ca423bd8b32ce156e00f31944662be63c5584fb20fed594a17ba7d59`,
System.map `78249c278a53b10ba3fd11c40f0331a59d76a62694061d8fbd67626ceb33130f` (after Sol R1:
the drain in the card's remove, the SYS_SLEEP gate, `unread` polarity; the first build was
`7ff2ddb1...`). sleepu DTB (`build-dtb.sh`):
`50c142a083979e4223b3e1731285371f8b89f25c3b04db577a8333502635f6f5`, unchanged by Sol R1 (DT
comment only; rebuilt byte for byte). The base DTB rebuilt from
26c8e3a8f reproduces r20's 24471cfc byte for byte. No host test covers a DT pin state or the
A5 card; the line is reads only. Build-only, not run. Sol R1 (CHANGES) is addressed: the IRQ-chip
explanation corrected (bank 1 is outside the chip, 22.2), the reads drained at a codec unbind,
the line only after a cycle that slept, `unread` for a failed IRQ1_CTRL read.

## 23. r21: every deep sleep woken at once by the BT UART's clock request (2026-11-26)

### 23.1 What r21 showed

r21 ran madera-a f2e75fd6a (sleepu DTB 50c142a0). Evidence (PC, read-only):
`tools\trial-romram-20261104\int16-sleepu-r21-run-20261126-203209\` (`run-sheet-evidence.txt`,
`serial-ready.bin`, `pstore\`, `post-run-checks.txt`).

- Step 1 (s2idle 15 s): PASS, `wake irq 84 s2mps18-irq` (RTC).
- **The codec fix holds** (22.5). After each deep cycle: `codec IRQ after the deep sleep:
  IRQ1_STATUS_1 0x0 (0) BOOT_DONE clear; driver's IRQ1_MASK_1 0x1200 (0) IRQ1_CTRL 0x4400 (0,
  active low); irq 109 enabled`. No `nobody cared`, no `Disabling IRQ`.
- **Step 2 (deep), tries 1 and 2: woken at once.** `deep: CPU_SUSPEND fn=0xc4000001
  state=0x3000000 0x60c=0x37eb7e39 (required 0x100102) 0x610=0xd00f6e7e INFORM=0x4 GRP2 en=0xff
  wdt armed 80s`, then `deep cycle: slept psci=0 cal=0 WAKEUP_STAT=0x80000000/0x8 EINT_PEND=0x0
  0x20 0x0 0x0 0x60c=0x37eb7e39 0 ms`, `wakeup: WAKEUP_STAT bit 31 (SPI -1, no Linux IRQ)`, and
  the plan line `suspended 0 ms back -14567 ms from the alarm (fired 0) wake irq 0 none ...
  RETRY: woken-before-the-alarm` (try 2: -14565 ms). Both cycles thawed 8 of 8, watch `failed 0`.
- Unchanged: `GPIO pads restored before the CAL exit ...: 17 of 17 banks ..., 15 retries, 5
  banks with output DAT not read back`, then `0 of 5 banks still not read back` after the
  release. BOOT_DONE is clear, so by 22.5 gpg1 was never one of the 5. The BT UART restore:
  `UART resume restoring context (changed 0x3f, UINTP=0x8 UINTSP=0x0 UINTM=0x0 -> 0xf)` and
  `UART deep resume startup (slept 1): ... after the clear, before request_irq: UINTP 0x0
  UINTSP 0x4`.

The same status follows every deep cycle that has slept: four cycles, two tries each in r20 and
r21 (each line is in the capture twice, kernel log and logcat). r20 try 1 and r21 tries 1 and 2:
`deep cycle: slept psci=0 cal=0 WAKEUP_STAT=0x80000000/0x8 EINT_PEND=0x0 0x20 0x0 0x0
0x60c=0x37eb7e39 0 ms`. r20 try 2: `WAKEUP_STAT=0x80000001/0x8 EINT_PEND=0x0 0x20 0x4 0x0` (the
codec EINT on top). WAKEUP_STAT2 is 0x8 in all four. r12 is no evidence for this: its one deep
cycle never reached the entry (`deep cycle: aborted by a wakeup event ... WAKEUP_STAT=0x0/0x0
EINT_PEND=0x0 0x0 0x0 0x0 0x60c=0x0 0 ms`).

### 23.2 Root cause: UART_BT's USI keeps requesting its clock (CLKREQ_ON) into SYS_SLEEP

- **The source is WAKEUP_STAT2 bit 3, not bit 31.** 4.9 decodes WAKEUP_STAT bits 1-30 as SPIs
  (`WAKEUP_STAT_SYSINT 0x7FFFFFFE`, K49 `exynos-pm.c:46`) and then each extra status word from
  its own table (`exynos_show_wakeup_reason_detail()`, `:167-193`). For 0x640 that table is
  `extra_wakeup_stat_irqno { wakeup_stat4 { irqno = <100 98 35 422 422 108>; } }` (K49
  `exynos9810-crownlte_eur_open_26.dts:4884-4890`): bit 3 is SPI 422, `uart@10840000`
  (`:9465`), the BT UART (INTID 454, 6.12 IRQ 80 `10840000.serial`, the r19 storm line). 4.9
  would have logged this wake as SPI 422. The 6.12 driver read 0x640 but decoded only
  WAKEUP_STAT, so it printed bit 31 with no SPI.
- **The wake masks are 4.9's.** 6.12 writes the SYS_SLEEP column of 4.9's `wakeup-masks`. The
  values are below. WAKEUP_MASK4 (0x644) is 0, so every WAKEUP_STAT2 source is enabled, on 4.9
  as here. Neither kernel clears WAKEUP_STAT, WAKEUP_STAT2 or EINT_PEND before the entry: 4.9 only
  reads them (`exynos-pm.c:92-137, 216`), and the CAL/APM owns them. So the order of the clears
  and the arming does not differ either.

| Register | 4.9 at SYS_SLEEP entry | 6.12 at deep entry (r21) |
|---|---|---|
| 0x60c EINT_WAKEUP_MASK | `exynos_eint_wake_mask`: 1 = masked, cleared by `irq_set_wake` (`pinctrl-exynos.c:448-466`, `exynos-powermode.c:639`). Not measured | 0x37eb7e39, armed by pinctrl the same way. Enabled: bits 1 (PMIC gpa0-1), 2, 6, 7, 8 (touch), 15, 18 (codec gpa2-2), 20 (power key gpa2-4), 27, 30, 31 |
| 0x610 WAKEUP_MASK | 0xd00f7e7e (`wakeup-mask`, SYS_SLEEP column) | 0xd00f7e7e written, 0xd00f6e7e read (bit 12 RO) |
| 0x614 WAKEUP_MASK2 | 0xffff00ff | 0xffff00ff |
| 0x618 WAKEUP_MASK3 | 0xffff00ff | 0xffff00ff |
| 0x644 WAKEUP_MASK4 | 0x0 | 0x0 |
| 0x61c EINT_WAKEUP_MASK2 | read only (decode), never written | not touched |
| UART_BT USI_OPTION (+0xc8) | **0x4, CLKSTOP_ON** (UART suspend, below) | **0x3, CLKREQ_ON** (`108400c0.usi: USIv2 configured: sw_conf=none con=00000000 option=00000003` at probe and after every resume in r21) |

- **The difference is the USI wrapper.** 4.9 ran with `CONFIG_SERIAL_SAMSUNG_HWACG=y`. Its help
  text says "System power mode will goes into suspend state only when UART UCON Tx, Rx bit was
  disabled". In every suspend, `s3c24xx_serial_suspend()` (K49 `samsung.c:2342-2373`) clears the
  UCON Rx/Tx IRQ modes and calls `exynos_usi_stop()` (`:1575-1582`): `USI_OPTION =
  USI_HWACG_CLKSTOP_ON`, "this makes the Q-ch state enter into STOP state by driving both the
  IP_CLKREQ and IP_BUSACTREQ as low". 6.12's `exynos-usi` sets CLKREQ_ON at probe and in
  resume_noirq (`samsung,clkreq-on`, "continuously provide the clock") and had no suspend
  callback. So UART_BT's clock request stays up through the deep entry.
- **Why bit 3 is the clock request and not the UART interrupt.** At the entry the port is shut
  down (`s3c64xx_serial_shutdown()`: UINTP and UINTM both 0xf, IRQ freed, 21.2), so its
  interrupt output is low. The `UINTP=0x8` (MODEM) in the restore line is latched after the reset
  that SYS_SLEEP applies (UINTM back at 0). That is the wake-up side of the cycle, which 21.3
  already handles. The 4.9 table has nothing for the three I2C-mode USIs that also have
  `samsung,clkreq-on` in the sleepu DTB (touch 104b00c0, 143600c0, NFC 108e00c0), and no other
  WAKEUP_STAT2 bit is ever set. So the PMU input is specific to UART_BT, and its only signal
  that is active at the entry is the forced clock request. *Inference, not measured.* 4.9's
  table names both bit 3 and bit 4 as SPI 422, and which signal each one carries is not in
  any 4.9 source. r22 decides it (23.5).
- **WAKEUP_STAT bit 31.** It is set together with WAKEUP_STAT2 in all four cycles. It is masked in
  0x610 at the entry (bit 31 set), and the APM's sleep and SICD exit sequences clear it (K49
  `flexpmu_cal_system_exynos9810.h:2626, 2636, 2684, 2757`, `WAKEUP_MASK [31] <- 0`; the `#else` of
  `#ifndef ACPM_FRAMEWORK`, i.e. the APM firmware's copy, not built into the AP kernel). It
  reads as a summary or status flag, not a source of its own.
  4.9 never decodes it. *Inference.* The r22 entry line shows whether it is already set before
  the call.
- **EINT_PEND word 1 = 0x20** is gpa1-5 (SD card detect), masked in 0x60c (bit 13): unrelated
  to the 0x8 (22.1).

### 23.3 Fix (wake31-a, from f2e75fd6a)

- **5b40ceb67 `soc: samsung: exynos-usi: stop a UART block's clock request for sleep`.**
  `exynos_usi_suspend_noirq()` clears CLKREQ_ON and sets CLKSTOP_ON (read-modify-write, pclk
  and ipclk on around it) for a USIv2 block that is in UART mode and has `samsung,clkreq-on`.
  It runs after the protocol child's suspend_noirq (the UART has saved its context), and
  `exynos_usi_resume_noirq()` already configures the block again (CLKREQ_ON back, read back on
  9810). Nothing else touches the UART between the two. I2C-mode blocks are left alone: 4.9's
  I2C driver defines USI_OPTION but never writes it (`i2c-exynos5.c:189-193, 1287-1316`). UCON is
  not touched: CLKSTOP_ON drives the request low whatever UCON says, and the port is shut down.
  No PMU write, no DT change. **Changed in fix round 2 (23.7):** Exynos9810 only, deep (mem)
  cycles only, and the UART clears its UCON RX/TX modes first, as 4.9 did.
- **b5b3d7b45 `soc: samsung: exynos9810-sleep: decode WAKEUP_STAT2, log the entry state`.** This
  is diagnostic, with one DT property: `samsung,wakeup-stat2-irqno = <100 98 35 422 422 108>` (4.9's
  `wakeup_stat4`) in `exynos9810-crownlte-sleep1.dtsi`. Each WAKEUP_STAT2 bit goes to the
  wakeup_reason log as its IRQ (bit 3: IRQ 80 `10840000.serial`), else `wakeup: WAKEUP_STAT2
  bit N (SPI S, no Linux IRQ)`. One line per logged deep entry, right after `deep: CPU_SUSPEND`
  (same log limit, buffered like it): `deep: before the entry: 0x614=.. 0x618=.. 0x644=..;
  WAKEUP_STAT=../.. EINT_PEND=.. .. .. ..` (masks read back, pending state just before the call;
  0x60c and 0x610 are already in the CPU_SUSPEND line). The line reads only.

**What still wakes the phone from deep.** The fix changes no wake mask. All are as in r21: 0x60c
EINTs (power key gpa2-4, which `.enter` requires; PMIC gpa0-1 = RTC alarm, s2mps18 IRQ 84, so
also charger/PMIC events through the PMIC; codec gpa2-2; touch), the 0x610 enabled SPIs (4.9's
SYS_SLEEP set) and every WAKEUP_STAT2 source. The UART loses no working wake: SYS_SLEEP resets
it (`changed 0x3f`), so it never received across a deep sleep. 4.9 stopped its clock in every
suspend and woke for Bluetooth through the host-wake EINT (K49 `bcm43xx.c:87`
`irq_set_irq_wake()`). Here BT_HOST_WAKE (gpa2-3, 0x60c bit 19) is not a wake source yet (BT
B1, `samsung-bcm43xx-bt.c:26`). That is not changed here; see 23.6. Wi-Fi host-wake (irq 89) and
USB/charger are unchanged.

### 23.4 Tests and build

- `e9810-sleep-test.sh`: 815 checks, 0 failures. It adds the DT `samsung,wakeup-stat2-irqno`
  against 4.9's `wakeup_stat4` and the decode helper `e9810_wakeup_stat2_spi()` (bit 0 is an
  SPI, bit 3 = 422, no SPI, out of range). The undo test passes 71 + 21 scenarios and the note
  buffer test. The clean-sleep-logged scenario now checks the new line's exact text (masks
  0x614/0x618/0x644, `WAKEUP_STAT=0x80000000/0x8`) and that it directly follows `deep:
  CPU_SUSPEND`. 4 mutants, all caught: the DT table, bit 0, the mask loop, the order of the two
  status words.
- No host test drives `exynos-usi.c`: it is two register writes in a PM callback. r22 is its
  test.
- W=1 clean for `exynos-usi.o` and `exynos9810-sleep.o`.
- Image (`make O=/mnt/ssd/r13-sol-out ARCH=arm64 LLVM=-18 -j2 Image`, crownlte-int14.config
  31502178 unchanged): `75e9d7fc363d5b9c32df37e652fd80f03c106a02228971337b29e8df92249596`
  (33808392 bytes), vmlinux `75940323b2342163937bd8d066be2fa9954e1be6ee3897301ff48025b2a3cef0`,
  System.map `aa1042a3cbfcc4f9ad591c3d2c680fb678e1fee0dedb561d8c08a629313795e4`.
- sleepu DTB (`build-dtb.sh`, KSRC this tree):
  `83a66b3d6a30adf52a0997262692a369455989c6573f2fcb38e2f53bcc791687`.
  The decompiled diff against r21's 50c142a0 (rebuilt byte for byte from f2e75fd6a) is the one
  added property.
- Build-only, not run.

### 23.5 What r22 must show

- **Step 2 (deep) sleeps.** `deep cycle: slept ... WAKEUP_STAT=<s>/<s2> ...` with a non-zero
  sleep time, the plan line `wake irq 84 s2mps18-irq` near `back 0 ms from the alarm (fired
  1)`, and PASS. WAKEUP_STAT2 bit 3 is gone. The RTC alarm shows as WAKEUP_STAT bit 0 (EINT,
  gpa0-1) with EINT_PEND word 0 bit 1.
- `deep: before the entry: 0x614=0xffff00ff 0x618=0xffff00ff 0x644=0; WAKEUP_STAT=<a>/<b>
  EINT_PEND=...` for each logged entry. It decides 23.2's two inferences:
  - <a>/<b> = 0x80000000/0x8 already before the call means the status is stale (never cleared
    since an earlier event). The resume status then says nothing about the wake, and the
    0 ms cause is still open.
  - 0/0 before and bit 3 after (if it still wakes) means UART_BT raised it during the entry.
    Then the clock request was not the source (or the stop did not hold), and the next item is
    the UART interrupt and the second bit (bit 4).
- If anything in WAKEUP_STAT2 still wakes: `Resume caused by IRQ 80` (or `wakeup: WAKEUP_STAT2
  <status>: bits <mask> have no Linux IRQ`, one line since fix round 3, 23.8) names it. The old `WAKEUP_STAT bit 31 (SPI -1 ...)` line may
  still print when bit 31 is set: it is not the source (23.2).
- **UCON at the entry (fix round 2, 23.7).** Before each deep cycle's `deep: CPU_SUSPEND`, one
  line for the BT UART (and one for any other Exynos9810 UART that is bound and is not a
  console, 23.8):
  `... 10840000.serial: UART deep suspend: UCON 0xf3c5 -> 0xf3c0 (RX/TX IRQ modes off), UINTM
  0xf`.
  The value after the arrow is read back and must have bits 0 and 2 clear (r21's UCON was
  0xf3c5). The line before the arrow may differ if the port was reopened with other settings;
  only the low nibble matters.
- After deep: `108400c0.usi: USIv2 configured: ... option=00000003` (CLKREQ_ON back), the BT
  UART restore and startup lines as in r21 (`changed 0x3f`, UCON back to the saved value),
  Bluetooth works (`bluetooth_on`, no `hci0 ... timeout`). A deep cycle that is aborted or
  refused after the UART's suspend_noirq shows `UART resume restoring context (changed 0x20,
  ...)`: only UCON (bit 5 of the context list) was changed, and BT keeps working.
- Everything r21 showed fixed stays fixed: codec line `BOOT_DONE clear ... irq 109 enabled`, no
  `nobody cared`, pads 17 of 17, RC0 link up, thaw 8 of 8, watch `failed 0`.
- s2idle (step 1) unchanged from r21: PASS through the RTC, no `UART deep suspend` line, and no
  USI stop (fix round 2: deep only).

### 23.6 Open items

- **The two inferences of 23.2.** Which UART_BT signal WAKEUP_STAT2 bits 3 and 4 carry, and what
  WAKEUP_STAT bit 31 means. The r22 entry line and the resume status settle the practical
  question (does deep now sleep, and was the status stale).
- **BT cannot wake the phone from deep (or s2idle).** BT_HOST_WAKE is not wake-armed in 6.12
  (BT B1), and the UART never could across SYS_SLEEP. 4.9 armed the host-wake EINT. This is
  needed for a daily driver and is the next BT item, not part of this fix.
- **I2C-mode USIs with `samsung,clkreq-on`** (touch 104b00c0, 143600c0, NFC 108e00c0). 4.9 never
  set CLKREQ_ON on I2C blocks. They raise no wake bit (no WAKEUP_STAT2 bit other than 3 in the four
  cycles), and their clock requests may still cost sleep current. They are left as they are
  until a current measurement says otherwise.
- **USI_OPTION bit 0** reads 1 on UART_BT (`option=00000003`); 4.9's `exynos_usi_init()` wrote
  0x2 (bit 0 clear). The read-modify-write keeps it. Its meaning is not in the 4.9 sources.
- (22.6) **The `5 banks with output DAT not read back` line** stays at 5 in r21 with BOOT_DONE
  clear, so gpg1 was never one of them. Those outputs change level over SYS_SLEEP. Naming them
  (bank:pins) in the line is the next diagnostic, and their 4.9 PDN entries are the next fix.
- (22.6) **UINTSP 0x4 after the clear** (r21 startup line `after the clear, before request_irq:
  UINTP 0x0 UINTSP 0x4`; 21.4 asked for UINTSP 0). Bit 2 is the TX source, under UINTM. An
  empty TX FIFO is a level condition, so the bit comes back right after its clear, and UINTP
  stays 0, so nothing latches. r21 also logged `UART IRQ without RX/TX pending: UINTP=0x0
  UINTSP=0x4 UINTM=0xe` twice at boot (22.2 s, 24.5 s, before any sleep), with no `nobody
  cared`. Not a sleep item. It stays open as a UART item.
- (22.6) Two SPI chip selects without a power-down state (gpp0-7, gph0-3). No recovery for a
  codec reset behind the driver.
- (21.5) TX bytes at deep entry for a wake-enabled tty, and a stuck RX/TX source with sparse
  real work: unchanged.
- (23.8) **A board with a UART console behind an Exynos9810 USI with `samsung,clkreq-on`.** That
  port keeps its UCON and its USI keeps the clock request in a deep suspend, so the request can
  still end each SYS_SLEEP at once, as in r21. Known limitation, not crownlte (no UART console).

### 23.7 Fix round 2 (Sol R1 on c73047270: CHANGES, 2026-11-26)

1. **HIGH NORMAL, `exynos-usi.c:402` (5b40ceb67): the stop ran on every USIv2 SoC.** The
   Exynos850 / E850-96 and GS101 wrappers were stopped too. A `no_console_suspend` console behind
   one of them keeps a configured UCON, so its write could spin in the TX-ready loop
   (`samsung_tty.c:3024`, `s3c24xx_serial_console_putchar()`) with the clock stopped. **Fix
   014bbcf2b:** a variant flag `sleep_stop_uart` (`exynos-usi.c:51`), set only in
   `exynos9810_usi_data` (`:103`). `exynos_usi_suspend_noirq()` (`:402-425`) returns at once
   without it, so other SoCs are as before 5b40ceb67.
2. **MED NORMAL, `:410`: the stop also ran in s2idle.** Serial core keeps a wake-enabled tty live
   and arms its IRQ there (`serial_core.c:2387-2391`), so stopping ttySAC1's clock request could
   keep its RX from waking the phone. **Fix (same commit):** stop only when
   `pm_suspend_target_state == PM_SUSPEND_MEM` (`:408-411`). The source is
   `kernel/power/suspend.c:574`. `suspend_devices_and_enter()` sets it for each suspend before
   `.begin` and before any device suspends, after `suspend_arbitrate()` (`:282-289`, called at
   `:737`) has run the sleep driver's arbiter. The arbiter (`e9s_arbiter()`) turns a deep
   request it refuses into PM_SUSPEND_TO_IDLE. The sleep driver's own per-cycle flag comes from the
   same state (`e9s_begin()`, `exynos9810-sleep.c:873`: `cyc.deep = state == PM_SUSPEND_MEM`),
   and samsung_tty.c already uses this test for its deep paths (`:211`, `:1448`).
   `exynos9810_sleep_deep_slept()` is not usable here: it is set in `.enter`, after every device
   has suspended. A deep cycle refused later (`.prepare`, syscore, `.enter`) still resumes
   through `exynos_usi_resume_noirq()`, which configures the block again. Hibernation's
   freeze/poweroff run with PM_SUSPEND_ON and skip the stop.
3. **MED NORMAL, `:410`: UCON kept its IRQ modes.** 4.9 cleared both modes and then stopped
   the USI in every UART suspend (K49 `drivers/tty/serial/samsung.c:2364-2368`: "disable Tx, Rx
   mode bit for suspend in case of HWACG", `ucon &= ~(S3C2410_UCON_RXIRQMODE |
   S3C2410_UCON_TXIRQMODE)`, `exynos_usi_stop(port)`). Its Kconfig help says why
   (`drivers/tty/serial/Kconfig:303-309`, SERIAL_SAMSUNG_HWACG: "System power mode will goes into
   suspend state only when UART UCON Tx, Rx bit was disabled"). 6.12 entered SYS_SLEEP with UCON
   0xf3c5. **Fix 2247d7ed9:** in the UART driver, `exynos9810_uart_suspend_noirq()`
   (`samsung_tty.c:2611`). For a mem cycle (same test as item 2), under the port lock and with
   both clocks on: save the context as before (UCON included, unchanged), then UINTM <- 0xf,
   then clear UCON bits 0 and 2, then read UCON back (`:2657-2663`). After the unlock it logs one
   line, `UART deep suspend: UCON <old> -> <read back> (RX/TX IRQ modes off), UINTM 0xf`. The
   order:
   - `uart_suspend_port()` in the suspend phase has already stopped TX/RX and shut down a port
     that is not wake-enabled.
   - The UART's suspend_noirq (the child) runs before the USI's (the parent): sources masked,
     then the modes off, then the wrapper stopped.
   - Resume: the USI's resume_noirq runs first (CLKREQ_ON back). Then
     `exynos9810_uart_restore_context()` (`:2676`, from `s3c24xx_serial_resume_noirq()`
     `:2845`) finds UCON different from the saved value. Under UINTM 0xf it writes back every
     changed register (UCON last) and reads each one back, then sets UINTM. All of this runs
     before `resume_device_irqs()` (`drivers/base/power/main.c:867`).
   - An aborted suspend takes the same path. A later device's failed suspend_noirq makes
     `dpm_suspend_noirq()` call `dpm_resume_noirq()` (`main.c:1459`), which resumes every device
     whose suspend_noirq completed (`is_noirq_suspended`, `:729`). The UART's restore runs
     whenever a context was saved. A deep cycle refused or woken later resumes normally. A
     failed port saves nothing and writes nothing, as before.
   - s2idle is unchanged.
   - Cost (**withdrawn in fix round 3, 23.8:** a console port is now left alone): a
     `no_console_suspend` console on such a port drops its lines from suspend_noirq to
     the restore of a deep cycle. It does not wait: `s3c24xx_port_configured()` (`:2970`) sees
     the modes off and `s3c24xx_serial_console_write()` returns. Before this fix it printed
     until SYS_SLEEP. No crownlte DT puts a console on a UART (no `stdout-path`, no `console=`),
     and the trials capture through USB serial and pstore.
4. **LOW FAULT, `exynos9810-sleep.c:2154`: a bad diagnostic table refused the driver.** **Fix
   814f1c877:** `e9810_wakeup_stat2_table()` (pure, `exynos9810-sleep.h:455`) accepts 1 to 32
   cells, each 0 or an SPI up to 987. Anything else (missing, empty, more than 32 cells, a read
   error, an SPI out of range) leaves the table all 0 and returns -1. The driver then warns once
   (`dev_warn_once`, so a deferred probe does not repeat it), logs every WAKEUP_STAT2 bit raw,
   and probes on (`exynos9810-sleep.c:2154-2166`). The property is documented with
   `samsung,wakeup-stat-irqno` in 6.8 (this driver has no YAML binding; its other private
   properties are documented in this file). `samsung,wakeup-stat-irqno` keeps its rule (exactly
   32 cells or absent, else refused): unchanged since sleep-1.
5. **LOW NORMAL, 23.1: the evidence count.** Corrected in place. r20 and r21 give four deep
   cycles that slept, all with WAKEUP_STAT2 0x8. r12's only deep cycle was aborted before the
   entry with WAKEUP_STAT 0x0/0x0. "22 cycles" in 23.2 and 23.6 now reads "four".

**Tests.**
- `e9810-sleep-test.sh`: 824 checks, 0 failures (9 new for the table: 4.9's 6 cells, missing,
  no value, a read error, 0 and 33 cells, 32 cells, an SPI past the GIC, 0 as "none"; the
  output is pre-filled so a missing zero fill shows). Undo test 71 + 21 scenarios and the note
  buffer: pass.
- `e9810-uart-resume-test.py`: 8 cases. Two are new: the deep cycle writes UINTM, then UCON
  0xf3c5 -> 0xf3c0, with the context keeping 0xf3c5, and the aborted-suspend restore brings
  UCON and UINTM back; in s2idle, suspend_noirq writes nothing.
- `e9810-uart-ops-test.py`: 16 cases. Case 14 (console): in a deep cycle the console drops
  `d1` after suspend_noirq without a TX wait. Case 12 now sets s2idle explicitly ("s2idle-like").
- `e9810-uart-startup-test.py`: 9 cases. Case 7 accepts the new suspend line.
- Mutants, all caught: 5 UART (no clear, RX mode only, UCON before the mask, also in s2idle,
  clear before the save) and 4 table (no length cap, no SPI range, no zero fill, partial copy).
- `exynos-usi.c` still has no host test: it is a flag and a state test in a PM callback. r22
  checks it.

**Build.** W=1 clean for `exynos-usi.o`, `samsung_tty.o` and `exynos9810-sleep.o`. Image from
814f1c877 (`make O=/mnt/ssd/r13-sol-out ARCH=arm64 LLVM=-18 -j2 Image`, crownlte-int14.config
31502178 unchanged): `55cab9d37a085dad46e9c7a4e7e2865ea710c5fbd2b216e4b6c969b1faf7460e`
(33808392 bytes), vmlinux `3b050b30642256e1eba916aac66736d4344031ede2753a2fd7f4cc114100f353`,
System.map `d875812666a14bf40f446cec41b24562a9a0d03882b8ef515d23199b9286858a`. No DT change:
the sleepu DTB stays `83a66b3d6a30adf52a0997262692a369455989c6573f2fcb38e2f53bcc791687`
(`/mnt/ssd/wake31-a-out/sleepu-wake31-a.dtb`). Build only, not run. What r22 must show: 23.5,
updated (the UCON line at the entry, s2idle without the stop).

### 23.8 Fix round 3 (Sol R2 on 4784a38e4: CHANGES, 2026-11-26)

Sol R2 confirmed the round-2 order (mask, UCON clear, wrapper stop), the deep-only test and the
resume and abort paths. Its three findings:

1. **HIGH NORMAL, `samsung_tty.c:3041`: a console write could race the UCON clear.**
   `s3c24xx_serial_console_write()` reads UCON before it takes the port lock (`:3052`), so a
   write could pass `s3c24xx_port_configured()` and then wait in the unbounded TX-ready loop
   (`s3c24xx_serial_console_putchar()`, `:3031`) after round 2 had cleared the TX mode.
2. **MED NORMAL, `samsung_tty.c:2660` and `e9810-uart-ops-test.py:1188`: console output was
   dropped** from a deep suspend_noirq to the restore (and over an aborted suspend). The test had
   been changed to expect that.
3. **LOW FAULT, `exynos9810-sleep.c:1523`: one note per raw WAKEUP_STAT2 bit.** The notes share
   the 16-entry buffer (`E9S_NOTES`) with the cycle's other lines, so many raw bits push those out.

**Decision.** Both console findings exist only for a UART console, and crownlte has none. No
locking is added. A console port is left in a deep suspend as before 5b40ceb67: no UINTM or UCON
change in the UART driver, and no wrapper stop for its USI.

**Fix 3d6c3d0ec (items 1 and 2).**
- `exynos9810_uart_suspend_noirq()`: `deep = deep && !uart_console(port)`
  (`samsung_tty.c:2634`). The mask, the UCON clear and the `UART deep suspend` line run only when
  `deep` is set (`:2666`, `:2679`).
- The wrapper learns this per suspend from the UART, by the UART telling it. Each
  suspend_noirq of the UART sends one report, right after that test and before the failed-port
  return (`:2635`): `exynos9810_usi_uart_may_stop(dev, deep)`. The function is at
  `exynos-usi.c:463` and is declared in `exynos9810-sleep.h:825`, with
  `IS_REACHABLE(CONFIG_EXYNOS_USI)`. It writes the report only into a parent bound to the
  exynos-usi driver. Any other parent is a no-op.
- `exynos_usi_suspend_noirq()` (`exynos-usi.c:409-418`) runs after its children. It takes the
  report once (reads it, then clears it) and stops the clock request only on a true report. The
  other conditions are as in round 2: 9810, UART mode, CLKREQ_ON, PM_SUSPEND_MEM. So a port that
  is not a console behaves as in round 2, a failed one included: it saves and writes nothing,
  and its wrapper is still stopped.
- The order, resume and abort paths are unchanged:
  - Order: report, mask and UCON clear in the child, then the stop in the parent.
  - Resume: `exynos_usi_resume_noirq()` configures the block. The UART restore writes UCON back.
  - Abort: a suspend aborted between the two suspend_noirq calls leaves a report but no stop.
    The wrapper's resume_noirq does not run (it never suspended). The UART's next suspend_noirq
    replaces the report before the wrapper reads it.
- **Why no console write can see the TX mode off.** The only UCON write that turned the TX mode
  off was round 2's clear, and console ports now skip it. Every other UCON write leaves the TX
  mode set or sets it again in the same write:
  - `enable_tx_pio()` and `enable_tx_dma()` (`:489-493`, `:509-512`) set it to CPU or DMA.
  - The RX mode, loopback, break and clock-source writes do not touch it.
  - `s3c24xx_serial_resetport()` writes `cfg->ucon` (`S5PV210_UCON_DEFAULT`, TX IRQ mode on).
  - The context restore writes the saved value back.

  A SYS_SLEEP reset (UCON 0) is fenced by `s3c24xx_serial_hw_ok()`, which the console write
  checks before it reads UCON (`:3048-3052`).
- **Known limitation.** A board with a UART console behind an Exynos9810 USI with
  `samsung,clkreq-on` keeps that clock request in a deep suspend. Deep may still be ended at
  once by it, as in r21. crownlte has no UART console (no `stdout-path`, no `console=`). It is
  added to the open items in 23.6.

**Fix c4b0d84e8 (item 3).** `e9s_report_wakeup()` collects the WAKEUP_STAT2 bits without a Linux
IRQ into a mask and logs one note after the loop (`exynos9810-sleep.c:1524-1530`): `wakeup:
WAKEUP_STAT2 <status>: bits <mask> have no Linux IRQ`. Mapped bits and the abnormal reason are
unchanged. WAKEUP_STAT (word 1) keeps its per-bit lines.

**Tests.**
- `e9810-uart-ops-test.py`: 17 cases.
  - Case 14 again expects a `no_console_suspend` console to print until SYS_SLEEP in a deep cycle.
  - New case 17 runs the real `exynos_usi_suspend_noirq()` and `exynos9810_usi_uart_may_stop()`
    with the UART and a USI_OPTION model.
  - A console port in a deep suspend keeps UCON and UINTM, logs no line, prints, and its
    wrapper keeps CLKREQ_ON (0x3).
  - A plain port is masked and cleared, and its wrapper is stopped (0x5, one write, clocks off
    again). A failed port's wrapper is stopped too (as in round 2).
  - The report is taken once. s2idle stops nothing.
  - A stale report from an aborted suspend is replaced by the console's next suspend_noirq.
  - A parent that is not a USI wrapper is never written.
- `e9810-uart-resume-test.py`: 9 cases. It adds the console case (no write, report false, the
  restore sets only UINTM). It checks one report per suspend_noirq: true for a deep cycle (a
  failed port included), false in s2idle.
- `e9810-uart-startup-test.py`: 9 cases.
- `e9810-sleep-test.sh`: 824 checks, 0 failures. Undo test 71 + 21 scenarios, the note buffer,
  and the new wakeup report test. It runs the real `e9s_report_wakeup()` (extracted as
  `real_report_wakeup()`):
  - 32 bits with 4.9's table: two IRQ 80 reasons and one note with mask 0xffffffe7.
  - No table: one note and the abnormal reason.
  - WAKEUP_STAT2 clear: no note.
  - An early return: nothing.
- Mutants, 9 of 9 caught:
  - no console skip;
  - no report;
  - a report that is always true;
  - the report after the failed-port return;
  - the wrapper ignores the report;
  - the report is not taken once;
  - no parent-driver check;
  - one note per STAT2 bit;
  - the wrong mask in the note.

**Build.** W=1 clean for `exynos-usi.o`, `samsung_tty.o` and `exynos9810-sleep.o`. Image from
c4b0d84e8 (`make O=/mnt/ssd/r13-sol-out ARCH=arm64 LLVM=-18 -j2 Image`, crownlte-int14.config
unchanged): `ef040b09438dcfc0516a69aa85e622b01f698caecf642e20274105b1545286c5`
(33808392 bytes), vmlinux `90f5ac15ad3472e1bd67f1854e29a4c1aaa050c387780c109f277f3094879be9`,
System.map `0eb9872e3fcd7e4aad0a79f8b4e5aede0d4e7ae42c54598eafa11ce337dc4f97`. No DT change:
the sleepu DTB stays `83a66b3d6a30adf52a0997262692a369455989c6573f2fcb38e2f53bcc791687`.
Build only, not run. For r22 (23.5): the BT UART is no console, so its lines are as in round
2. An unmapped WAKEUP_STAT2 bit now shows as the one-line form.

## 24. r22: the wake status is already set before the entry (2026-11-26)

### 24.1 What r22 showed

r22 ran wake31-a 3f048e8df (Image ef040b09 from c4b0d84e8, sleepu DTB 83a66b3d). Evidence (PC,
read-only): `tools\trial-romram-20261104\int16-sleepu-r22-run-20261126-220045\`
(`run-sheet-evidence.txt`, `capture.log`, `pstore\`). Step 1 (s2idle 15 s): PASS, `wake irq 84
s2mps18-irq`. Step 2 (deep), tries 1 and 2, same lines:

- `samsung-uart 10840000.serial: UART deep suspend: UCON 0xf3c5 -> 0xf3c0 (RX/TX IRQ modes off),
  UINTM 0xf`: the round 2/3 UART change ran (23.7, 23.8).
- `deep: CPU_SUSPEND fn=0xc4000001 state=0x3000000 0x60c=0x37eb7e39 (required 0x100102)
  0x610=0xd00f6e7e INFORM=0x4 GRP2 en=0xff wdt armed 80s`, then `deep: before the entry:
  0x614=0xffff00ff 0x618=0xffff00ff 0x644=0x0; WAKEUP_STAT=0x80000000/0x8 EINT_PEND=0x0 0x20 0x0
  0x0`.
- `deep cycle: slept psci=0 cal=0 WAKEUP_STAT=0x80000000/0x8 EINT_PEND=0x0 0x20 0x0 0x0
  0x60c=0x37eb7e39 0 ms`, `Resume caused by IRQ 80`, the plan line `suspended 0 ms back -14571
  ms from the alarm (fired 0) wake irq 0 none ... RETRY: woken-before-the-alarm` (try 2: -14574
  ms).
- After resume: `108400c0.usi: USIv2 configured: ... option=00000003`, pads, RC0 link, thaw 8 of
  8, codec `BOOT_DONE clear`, watch `failed 0`. No hang, no panic.

So the status, and EINT_PEND word 1 = 0x20 (gpa1-5), is set **before** the firmware call, on the
first deep try of the boot too. `slept` means the call returned through `cpu_resume`: SYS_SLEEP
was entered and ended at once. `Resume caused by IRQ 80` is only the 23.3 decode of WAKEUP_STAT2
bit 3: the status was set before the entry, so it does not say what ended this sleep.

### 24.2 How 4.9 and the CAL treat the wake status

- **4.9 never writes WAKEUP_STAT (0x600), WAKEUP_STAT2 (0x640) or a wakeup EINT_PEND bit at a
  SYS_SLEEP entry or after it.** `exynos_pm_syscore_suspend()` (K49 `exynos-pm.c:291-316`) calls
  `exynos_prepare_sys_powerdown()` (`exynos-powermode.c:646-659`): the idle-IP masks,
  `exynos_set_wakeupmask()` (`:633-644`, 0x60c and the `wakeup-masks` column), then
  `cal_pm_enter()` (`cal-if/cal-if.c:217-220` -> `pmucal_system_enter()`,
  `pmucal_system.c:15-38`). `exynos_pm_syscore_resume()` (`exynos-pm.c:318-330`) runs
  `cal_pm_exit()` or `cal_pm_earlywakeup()` (`exynos-powermode.c:673-678`), then
  `exynos_show_wakeup_reason()` (`exynos-pm.c:196-230`), which only reads (`:216`, `:92-137`,
  `:167-193`). A grep of K49 `arch/arm64`, `drivers/soc`, `drivers/pinctrl`,
  `drivers/irqchip`, `drivers/firmware` and `kernel` for `wakeup_stat` finds no other access.
- **The CAL does not clear them either.** The AP-side SYS_SLEEP sequences
  (`flexpmu_cal_system_exynos9810.h`, `#ifndef ACPM_FRAMEWORK`): `enter_sleep` (`:125-129`: GRP2
  enable, GRP1 clear, PMU event enable GRP2), `exit_sleep` (`:1237-1278`: GRP2 off and clear,
  DRCG, pad retention release) and `earlywkup_sleep` (`:1280-1285`: GRP2 off, GRP1 and GRP4
  clear). The INTR_GEN "clears" are the PMU_INTR_GEN block at 0x14070000, not the wake status.
  The APM's own copy (`#else`, not built into the AP kernel): `pmucal_apm_pmu_init`
  (`:2567-2613`) clears and enables the INTR_GEN groups; `soc_sequencer_sleep_down`
  (`:2641-2681`) and `soc_sequencer_sleep_up` (`:2683-2714`) touch no 0x600/0x640. The only
  wake register they write is WAKEUP_MASK bit 31 <- 0 on the way up (`:2684`, also SICD
  `:2626`, `:2636`, USBL2 `:2757`).
- So the earlier claim ("neither kernel clears WAKEUP_STAT before entry", 23.2) holds, CAL
  sequences included. Who clears it on 4.9, if anyone, is outside the sources (APM firmware,
  EL3, or the PMU itself at the start of its sequence). Which of WAKEUP_STAT, WAKEUP_STAT2 or a
  live wake input makes the PMU abort or end SYS_SLEEP is not in any source either: no
  sequence reads 0x600/0x640.
- **EINT_PEND.** 4.9 clears a wakeup EINT's pending bit only in that EINT's own ack, write 1 to
  clear (K49 `pinctrl-exynos.c:127-129`). Nothing clears pending bits of masked or unrequested
  EINTs.
- **gpa1-5 (EINT_PEND word 1 = 0x20) is not relevant.** It is 0x60c bit 13 (gpa1 is EINT
  bits 8-15), and 0x60c = 0x37eb7e39 has bit 13 set: masked for the PMU, as 4.9 also sets it
  for an EINT that is not wake-enabled (`exynos_set_wakeupmask()`). 4.9's decode skips such
  bits too (`exynos-pm.c:105-106`). The per-bank EINT_MASK in GPIO_ALIVE gates the GIC
  interrupt, not the PMU wake. It has been pending in every deep cycle since r20, with and
  without the 0 ms return.
- **The only kernel clear in tree** is mainline Exynos after a failed entry
  (`arch/arm/mach-exynos/pm.c:111`, `exynos_pm_central_resume()`: `pmu_raw_writel(0x0,
  S5P_WAKEUP_STAT)`, "clear the wakeup state register"). That is an older PMU; whether the 9810
  register takes a write of 0 or of 1 is not documented anywhere available.

**What the pre-entry read cannot tell.** A stale latch fits: the status accumulates (r20 try 2
had bit 0 *added*: `0x80000001/0x8`), nothing in either kernel clears it, and it can be 0 after
a boot (r12's aborted cycle read `0x0/0x0`). A live source fits too: the USI stop and the UCON
change ran before r22's entry, and bit 3 is still there at the call, unchanged. A stale bit
that the PMU treats as pending would end each SYS_SLEEP at once, exactly as seen; so would a
live one.

### 24.3 Fix (wakeclr-a, from 3f048e8df)

*Superseded in part by 24.8: the clear moved to `.prepare_late`, the settle time and the read back
in `.enter` are gone, and the lines changed.*

**eef4e294f `soc: samsung: exynos9810-sleep: clear the PMU wake status before the deep entry`.**

- `e9s_wake_status_clear()` (`exynos9810-sleep.c:1174`), called once in `e9s_enter()`
  (`:1293`): after the masks are written, the CAL is armed and the last `pm_wakeup_pending()`
  check has passed, before the log limit decision (so every deep entry clears, logged or not),
  and before the call. For each of WAKEUP_STAT and WAKEUP_STAT2 that reads non-zero: write 0
  (mainline's method), read back; if a bit still reads set, write that value back (in case the
  register is write-1-to-clear) and read back. Then `udelay(100)` (more than three 32.768 kHz
  periods) and read both again. A word that reads 0 is not written.
- No new wake mask, no EINT_PEND write, no other register. The masks, the CAL arming and the
  firmware call are unchanged. A cycle refused or cancelled before that point writes nothing.
- Daily code path (not trial-gated): it is a fix, not a diagnostic.
- Residual risk: a wake event that would latch only in the status registers (not in EINT_PEND,
  not as a live input), arriving in the few microseconds between the last wakeup check and the
  clear, is lost and the phone sleeps until the next wake. EINTs stay pending in EINT_PEND,
  which is not touched.

**The r23 line** (a note, under the existing log limit, right after `deep: before the entry`,
which now shows the state *before* the clear):

`deep: wake status clear: write 0 -> <a>/<b>, write back -> <c>/<d>, 100 us later <e>/<f>
(<class>); EINT_PEND=<w0> <w1> <w2> <w3>` (on the phone a 0 prints as `0x0`; the host test's
libc prints `0`)

`<class>` is from the pure helper `e9810_wake_clear_class()` (`exynos9810-sleep.h:495`), the
worst over both words:

| class | meaning |
|---|---|
| `clean` | nothing set before or after |
| `cleared: stale latch` | bits were set, a write cleared them, none came back in 100 us |
| `new bits: an event during the entry` | a bit not set before is set at the end |
| `set again: live source` | a bit a write cleared is set again |
| `not cleared: read-only or held` | no write cleared a bit and it is still set |

### 24.4 Tests and build

- `e9810-sleep-test.sh`: 836 checks, 0 failures (12 new for the class). Undo test 71 + 21
  scenarios, the note buffer, the wakeup report, and 9 new wake status clear scenarios
  (`test_wake_clear()`): r22's state with a write-0 register (one write per word, line
  `cleared: stale latch`), write-1-to-clear (write back clears), a live STAT2 bit 3 in both
  models (`set again: live source`), read-only (`not cleared`), a new bit 0 during the settle
  time, the log limit spent (cleared, no line), a cycle cancelled after the CAL arming (nothing
  written). The mock PMU accepts writes only to 0x600/0x640 and only between the CAL arming and
  the SMC. The script checks the call's place in `e9s_enter()` and the settle constant.
- 12 mutants, all caught: no write back, no settle delay, the late read replaced by the write
  back read, the clear before the CAL arming, the clear only with the log line, the before line
  read after the clear, only WAKEUP_STAT cleared, a write of an all-zero word, and four in the
  class (no STUCK, BACK without the pre bit, first word only, last word wins).
- W=1 clean for `exynos9810-sleep.o`.
- Image (`make O=/mnt/ssd/r13-sol-out ARCH=arm64 LLVM=-18 -j2 Image`, crownlte-int14.config
  31502178 unchanged): `c1baebeeb4679fab4ee158430c5aa04352280e86c1698083c408e14f5e21b91b`
  (33808392 bytes), vmlinux `baf972ab1ac76db4777e622a688fdce067813088911e94073e3f5d0144326039`,
  System.map `9072ac5008e0fb2dae7853481be6654361eeb3cc97b5323470d67b5a4d6bd9d7`. No DT change:
  the sleepu DTB stays `83a66b3d6a30adf52a0997262692a369455989c6573f2fcb38e2f53bcc791687`
  (`/mnt/ssd/wake31-a-out/sleepu-wake31-a.dtb`). Build only, not run.

### 24.5 What r23 must show

*The line formats below are 24.3's. With 24.8 the clear prints its own line at `.prepare_late`,
and `deep: before the entry` carries the status at the call and the class; read 24.7's table.*

For each logged deep entry, in this order: `UART deep suspend: ...`, `deep: CPU_SUSPEND ...`,
`deep: before the entry: ...; WAKEUP_STAT=0x80000000/0x8 ...` (expected as in r22), then
`deep: wake status clear: ...`. Read the class:

- **`cleared: stale latch`, and step 2 sleeps** (`deep cycle: slept ... N ms` with N near 15000,
  plan line `wake irq 84 s2mps18-irq`, `back ~0 ms from the alarm (fired 1)`, PASS): the stale
  status was what ended SYS_SLEEP. The resume status is now this sleep's own: expect
  WAKEUP_STAT bit 0 (EINT) with EINT_PEND word 0 = 0x2 (gpa0-1, the PMIC), and no STAT2 bit 3.
- **`cleared: stale latch`, but still 0 ms**: the status was stale, and it was not what ended
  the sleep. The resume status is now meaningful: its bits (and `Resume caused by` /
  `have no Linux IRQ`) name the real source.
- **`set again: live source` with `<f>` = 0x8** (STAT2 bit 3 back within 100 us): UART_BT's
  input to the PMU is still driven after the USI stop and the UCON change. Candidates, in order:
  1. USI_OPTION bit 0. The stop keeps it (0x3 -> 0x5; now 0x4, 24.7); 4.9 wrote exactly 0x4 (K49
     `samsung.c:1581`). Its meaning is not in any 4.9 source (23.6).
  2. The stop does not hold (the write is not read back at the stop today; it is since 24.7).
  3. The other SPI 422 input. 4.9's table maps bits 3 and 4 both to SPI 422, so one of them is
     probably the UART interrupt request. UINTM 0xf (logged) should keep that low, so RX
     activity or a flow-control line of the BT chip is the remaining case.
  To name it, the next build needs a read back of USI_OPTION after the stop (one line next to
  `UART deep suspend`) and a try with 0x4 written as 4.9 did. r23 itself names only the
  register and bit and that it is live.
- **`set again` on WAKEUP_STAT bit 31 only**: bit 31 is a live summary or status flag
  (23.2), not a source; then look at the resume status of the other bits.
- **`not cleared: read-only or held`**: neither write reaches the bit. Either the register is
  read-only from the kernel and only the APM/PMU clears it, or the input was held all along.
  Next: whether the status changes over the entry at all (compare with the resume value).
- **`new bits: ...`**: an event in the entry window; the bits name it (bit 0 + EINT_PEND for an
  EINT).
- Unchanged from r22: s2idle step 1 PASS with no `UART deep suspend` line, the USI
  `option=00000003` after deep, pads 17 of 17, RC0 link up, thaw 8 of 8, codec `BOOT_DONE
  clear`, watch `failed 0`, no `nobody cared`.
- Not a fault: the clear line is missing for a cycle refused or cancelled before the call (it
  never cleared), and when the cycle log limit is spent (it still cleared).

### 24.6 Open items

- **Which signal WAKEUP_STAT2 bits 3 and 4 carry, and what WAKEUP_STAT bit 31 means** (23.6).
  r23's class settles stale vs live for the r22 state. If live, 24.5 lists the next steps.
- **Whether the 9810 status registers clear on a write of 0 or of 1.** r23's `write 0 ->`
  value shows it. If write 0 works, the write back never runs.
- **The residual window of 24.3** (an event that latches only in the status between the last
  wakeup check and the clear).
- Carried from 23.6, unchanged: BT cannot wake the phone from deep or s2idle (BT_HOST_WAKE not
  wake-armed, BT B1); the I2C-mode USIs with `samsung,clkreq-on` (touch 104b00c0, 143600c0, NFC
  108e00c0); USI_OPTION bit 0 (the stop now writes 4.9's 0x4, 24.7; its meaning is still
  unknown); the `5 banks with output DAT not read back` line (name the banks, then their 4.9
  PDN entries); UINTSP 0x4 after the clear (UART item); the two SPI chip selects without a
  power-down state (gpp0-7, gph0-3) and no recovery
  for a codec reset behind the driver; TX bytes at deep entry for a wake-enabled tty and a
  stuck RX/TX source with sparse real work (21.5); a board with a UART console behind an
  Exynos9810 USI with `samsung,clkreq-on` (23.8).

### 24.7 Add-on: the stop writes 4.9's USI_OPTION value (lead decision, 2026-11-27)

So that r23 does not need another round to name a live source, the deep stop now leaves
UART_BT's USI_OPTION as 4.9 left it at the entry.

**What 4.9 writes.** 4.9 writes USI_OPTION whole, never a read-modify-write:
- `exynos_usi_init()` writes `USI_HWACG_CLKREQ_ON` = 0x2 at probe and at every resume (K49
  `drivers/tty/serial/samsung.c:1570`, called from `:1046` and `:1730`).
- `exynos_usi_stop()` writes `USI_HWACG_CLKSTOP_ON` = 0x4 (`:1575-1582`), called in every UART
  suspend (`:2368`, CONFIG_SERIAL_SAMSUNG_HWACG).

The bits are defined in K49 `include/linux/serial_s3c.h`: `USI_OPTION` 0xC8 (`:49`), CLKREQ_ON
bit 1 and CLKSTOP_ON bit 2 (`:53-54`). The value does not depend on the mode. Only the UART
writes a stop value. The I2C and SPI drivers define the same bits but never write USI_OPTION
(`i2c-exynos5.c:189-193`, `spi-s3c64xx.c:151-156`), and the debug port writes only 0x2 at init
(`drivers/trace/exynos-condbg-dev.c:66`).

**Bit 0 is safe to clear.** No 4.9 source names bit 0 of USI_OPTION. It is not the block reset:
the reset is bit 0 of USI_CON (0xC4, `serial_s3c.h:48, 51-52`), which `exynos_usi_init()` writes
on its own. Since 4.9 always wrote 0x2 at init and 0x4 at the stop, its UART ran and suspended
with bit 0 clear from the first init on. It is 1 on 6.12 only because 6.12 keeps the reset or
bootloader value (`option=00000003` at probe).

**c4e0a4d12 `soc: samsung: exynos-usi: stop with 4.9's USI_OPTION value`.** This changes only the
existing stop: deep only, 9810 only, a non-console UART only (23.7, 23.8, gating unchanged).
- `exynos_usi_suspend_noirq()` (`exynos-usi.c:415`) reads USI_OPTION, writes 0x4
  (`:434`, was RMW 0x3 -> 0x5), reads it back once and logs one line per stop (`:440`):
  `108400c0.usi: USI deep stop: USI_OPTION 0x3 -> 0x4 (CLKSTOP_ON only, as 4.9), read back <v>`.
  It keeps the bits it cleared, other than CLKREQ_ON and CLKSTOP_ON, in `option_restore` (`:436`;
  0x1 on UART_BT).
- `exynos_usi_resume_noirq()` (`:446-462`): if `option_restore` is set, it turns the clocks on,
  ORs those bits back in and clears the field. Then it configures the block as before
  (CLKSTOP_ON off, CLKREQ_ON on). So the running value is 0x3 again after a SYS_SLEEP reset and
  after an aborted suspend (where the register still holds 0x4). The resume line stays
  `option=00000003`.

**What r23 shows.** Each deep entry now prints, after `UART deep suspend: ...` and before the
`deep:` lines:
`108400c0.usi: USI deep stop: USI_OPTION 0x3 -> 0x4 (CLKSTOP_ON only, as 4.9), read back <v>`.
`<v>` = 0x4 means the block holds 4.9's state at the entry. 0x5 means bit 0 cannot be cleared
(read-only or held). 0x6 or 0x7 means CLKREQ_ON did not drop (candidate 2 of 24.5). The line is
printed at every stop, not under the sleep driver's log limit (like the `UART deep suspend`
line).

*Updated for 24.8.* Since 24.8 the clear runs at `.prepare_late`, after this USI line, and prints
`deep: wake status clear: <pre0>/<pre1>, write 0 -> <a>/<b>, write back -> <c>/<d>` (its own log
limit, 16 lines). `.enter` writes nothing; its `deep: before the entry: ...; WAKEUP_STAT=<s0>/<s1>
(<class>) EINT_PEND=...` line reads the status right before the call and classifies it against the
clear. The window between the two reads holds the CPU freeze, syscore suspend (the masks, pinctrl's
0x60c), the CAL arming and `.enter`'s checks. Read the status at the entry together with `<v>`:

| at the entry (`before the entry` status, class) | means, with `<v>` = 0x4 | cannot show |
|---|---|---|
| 0/0, `cleared: stale latch`, step 2 sleeps (N ms near 15000, PASS) | The stale latch was removed, nothing latched again before the call, and the stale status was what ended SYS_SLEEP. Fixed. | Whether 0x5 would have re-raised bit 3 (both changes are in this build; 0x4 is 4.9's value and stays). |
| 0/0, `cleared: stale latch`, still 0 ms | The status was a stale latch and is not what ends the sleep: a live input ends it without having latched before the call, or the PMU latches it during its own sequence. The resume status names the source (24.5). | Which input, if the resume status is empty or only bit 31. |
| non-zero, `set again: live source` (e.g. 0/0x8) | Latched again between the hook and the call: a live source. With `<v>` = 0x4, candidates 1 and 2 of 24.5 are ruled out; candidate 3 (UART_BT's other SPI 422 input: its interrupt or RX/flow-control activity) remains, then the UINTP/UMSTAT at the entry. If `<v>` is not 0x4, the USI line names the bit that did not take. | When in the window it latched again (a level held all along or an edge in the window), and whether the source would also have set it after the call. A real event of the same bit since the clear reads the same way (bit 0: EINT_PEND names the pin; a wake-armed one aborts the suspend instead, 24.8). |
| `set again` on WAKEUP_STAT bit 31 only | As 24.5: bit 31 is a summary flag set again; read the other bits of the resume status. | What bit 31 is. |
| `not cleared: read-only or held` | Neither write at the hook took the bit, and it is set at the call. | Read-only versus held by its input all along (the hook line's `write 0 ->` value shows the register did not take the write; the two cases look the same). |
| `new bits: an event since the clear` | A bit that was 0 at the hook is set at the call: an event or a source that came up in the window, named by its bits (bit 0 with EINT_PEND for an EINT). | Whether the window's own writes (the masks, the CAL arming) raised it. |
| 0/0, `clean` | Nothing latched at the hook or since; the resume status is this sleep's own. | |

The rest of 24.5 is unchanged: the USI is back at `option=00000003` after each deep cycle, and
s2idle shows no `USI deep stop` line (no stop).

**Tests.**
- `e9810-uart-ops-test.py`: 17 cases. Case 17 now also runs the real `exynos_usi_resume_noirq()`,
  with a model of `exynos_usi_configure()` (its RMW). The stop expectation changes from 0x5 (old,
  bit 0 kept) to 0x4, and the case checks the line and `option_restore` 0x1. New sub-cases:
  - The aborted path (register still 0x4) and a SYS_SLEEP reset (USI_OPTION 0) both resume to
    0x3.
  - A stop that does not hold (CLKREQ_ON stuck) logs `read back 0x6`.
  - A block at 4.9's 0x2 stops to 0x4 and resumes to 0x2, with no extra write.
  - The console and s2idle paths log no line.
- `e9810-uart-resume-test.py` 9 and `e9810-uart-startup-test.py` 9 pass. `e9810-sleep-test.sh`:
  836 checks, 0 failures (undo 71 + 21, the note buffer, the wakeup report, 9 wake status
  clear scenarios).
- 9 mutants, all caught: the old RMW (0x5), CLKREQ_ON kept, the line prints the written value,
  no read back, no line, no bit 0 restore, the restore not cleared, the restore keeps bits 1-2,
  the restore without the clocks.

**Build.** W=1 clean for `exynos-usi.o`. Image from c4e0a4d12 (`make O=/mnt/ssd/r13-sol-out
ARCH=arm64 LLVM=-18 -j2 Image`, crownlte-int14.config 31502178 unchanged):
`e7444f649d6805d1fb81e90a53fdf9c67d2d08dbf02d58cd3f33b6b2059c8a77` (33808392 bytes), vmlinux
`7cbc3e89b10e444e809a38779a3bed0551fc2980d3882277924b0bd4247d5026`, System.map
`4d1ba93f5f353d7d41796c710c5562dc8cce36f20e2729cd660c1f0170e4d1ca`. No DT change: the sleepu DTB
stays `83a66b3d6a30adf52a0997262692a369455989c6573f2fcb38e2f53bcc791687`. This build replaces
24.4's c1baebee for r23. Build only, not run.

### 24.8 Fix round 2 (Sol R1 on 4d64632e5: CHANGES, 2026-11-27)

**Findings.**
- HIGH, normal use (`exynos9810-sleep.c:1180`, `:1289` at 4d64632e5): `.enter` cleared the status
  after its last `pm_wakeup_pending()` check, with CPU interrupts off. A power key (or other) wake
  edge that latched in WAKEUP_STAT in that window was erased, and the phone could sleep through
  the press. 24.3 called this the residual window; it is a lost wake, not a residual.
- LOW (`:1193`): the 100 us settle always ran with interrupts off, and the class claimed more
  than one read can show.

**Lead decision.** Clear earlier, where wake IRQs can still abort the suspend, and write nothing
in `.enter`.

**Where the hook runs (6.12 `kernel/power/suspend.c`).** `suspend_enter()`:
`dpm_suspend_noirq()` (`:479`, which runs `suspend_device_irqs()` first,
`drivers/base/power/main.c:1455`, and then every noirq suspend, the USI deep stop included), then
`platform_suspend_prepare_noirq()` (`:488`), which calls `suspend_ops->prepare_late()` for a
non-s2idle state (`:323-330`). After it: `pm_sleep_disable_secondary_cpus()` (`:501`; the
freeze checks `pm_wakeup_pending()` per CPU, `kernel/cpu.c:1922`), `arch_suspend_disable_irqs()`
(`:507`), `syscore_suspend()` (`:513`), the final `*wakeup = pm_wakeup_pending()` (`:517`), and
`suspend_ops->enter()` only without a wakeup (`:526`). `.prepare_late` is therefore the latest
platform hook after the noirq phase and before CPU interrupts go off. (`include/linux/suspend.h`
still describes it as running after the late phase; the code calls it after the noirq phase.)

**Why no real wake is lost.** After the clear, an edge either:
- raises its wake-armed IRQ while CPU interrupts are on. After `suspend_device_irqs()` such an
  IRQ calls `pm_system_irq_wakeup()` (`kernel/irq/pm.c:16-23`, `drivers/base/power/wakeup.c:1061`),
  so the CPU freeze, the core's final check or `.enter`'s two checks abort the suspend, or
- latches once CPU interrupts are off. Nothing writes the status after the hook (`.enter` only
  reads it; syscore suspend and the CAL arming do not touch 0x600/0x640, 24.2), so the PMU sees it
  at the entry.

What the clear erases are latches from before the hook. An event of a wake-armed Linux IRQ before
the hook already reached Linux, through its IRQ handler and wakeup event before the noirq phase or
`pm_system_irq_wakeup()` during it, so the suspend aborts without the latch. Every EINT the PMU can
take (0x60c bit clear) is armed by `irq_set_wake()` (pinctrl, the 0x60c ownership rule), so bit 0
falls in this case.

**Sources only the PMU latch can see.** The other enabled sources have no wake-armed Linux IRQ
on 6.12:
- WAKEUP_STAT bits 7, 8, 15, 27 (no SPI in 4.9's table) and 20-26, 29 (SPI 440, 441, 442, 75, 69,
  74, 71, 70). In the 4.9 DT, 69 is the CP mailbox (`mcu_ipc@14170000`), 74 and 440 are the
  modem's `mif_pdata`, and the rest are CP/CHUB/VTS (section 2).
- Every WAKEUP_STAT2 bit (0x644 = 0): SPI 100, 98, 35 (SPEEDY), 422 (UART_BT, bits 3-4), 108.

The 6.12 sleepu DT has none of these SPIs except 422 (`exynos9810-crownlte-clocks.dtsi:375`),
and the UART_BT IRQ is freed at the entry, with BT_HOST_WAKE not wake-armed (BT B1). The CP is
never booted (G11), so no CP or modem event can come. An event of one of these sources before
the hook is erased, but nothing on 6.12 waits for it. Before wakeclr-a, such a latch only ended
SYS_SLEEP at once with no Linux wakeup to handle (r22: `RETRY: woken-before-the-alarm`). After the
hook, their events still latch and end the sleep as before. If a later driver arms one of these
IRQs for wake, it falls in the first case.

**The change (code commit after 4d64632e5).**
- New `e9s_prepare_late()` (`exynos9810-sleep.c:1209`), registered as `.prepare_late`
  (`:2109`). It runs for a deep cycle only and calls `e9s_wake_status_clear()` (`:1173`, the same
  write 0 and write back, minus the settle and the late reads). Then it prints one line under its
  own log limit (`e9s_wclr_ll`, `:353`, 16 lines, about e9s_ll's 32 events at two per cycle).
  Interrupts are on, so it is a plain line, not a note:
  `deep: wake status clear: <pre0>/<pre1>, write 0 -> <a>/<b>, write back -> <c>/<d>`.
- `.enter` writes nothing and waits for nothing. After its last wakeup check it reads
  WAKEUP_STAT/STAT2 once (`:1319`, every cycle). The `deep: before the entry` line (`:1341`) now
  prints that read and the class: `...; WAKEUP_STAT=<s0>/<s1> (<class>) EINT_PEND=...`. Its
  separate clear note is gone. The class helper (`exynos9810-sleep.h:497`) is unchanged; `late`
  is now the read at `.enter`. "new bits" reads "an event since the clear".
- The driver header's hardware-write list names the clear. EINT_PEND, the masks, the CAL and the
  USI 0x4 change (24.7) are unchanged.

**What r23 shows.** After `UART deep suspend` and `USI deep stop`, the clear line, then
`deep: CPU_SUSPEND` and `deep: before the entry` with the status at the call. Read them with
24.7's table. With r22's state, the expected fixed case is `deep: wake status clear:
0x80000000/0x8, write 0 -> 0x0/0x0, write back -> 0x0/0x0` and then `WAKEUP_STAT=0x0/0x0 (cleared:
stale latch)`. Not a fault: no clear line for s2idle, for a cycle refused at `.prepare` or before,
or once its limit is spent (it still clears). A cycle aborted after the hook has cleared and has
no `before the entry` line.

**Tests.**
- `e9810-sleep-test.sh`: 836 checks, 0 failures (one class label reworded). Undo 71 + 21
  scenarios, the note buffer, the wakeup report, and 11 wake status clear scenarios
  (`test_wake_clear()`). The mock PMU now accepts status writes only inside
  `e9s_prepare_late()` (`prepare_late()` wrapper, before the CAL arming), so any write from
  `.enter` fails every cycle scenario. The scenarios:
  - Updated: clean, r22 write-0, write-1-to-clear, live STAT2 bit 3, live both with W1C,
    read-only, and an EINT latched after the clear (`new bits`, kept for the call).
  - Both limits spent: cleared, no line.
  - New: s2idle writes and prints nothing.
  - New: a power key press after the clear (EINT latched, `pm_system_irq_wakeup()` modelled as the
    core's final check seeing it). The core aborts, `.enter` never runs, nothing is armed or
    called, and the latch is not erased.
  - New: the same press seen by `.enter`'s last check. Cancelled and disarmed, the latch kept.
  The thaw-log scenario checks the hook line before `deep: CPU_SUSPEND` and `WAKEUP_STAT=0/0
  (cleared: stale latch)` in the before line. The script checks `.prepare_late` registered, a
  single clear call site, the deep gate before the clear and the clear before the line in the
  hook, no `pmu_wr`/`regmap_write`/delay/clear in `.enter`, and the read after the last wakeup
  check and before the log limit decision.
- 15 mutants, all caught: the clear back in `.enter` (added, or moved), no deep gate, hook not
  registered, no write back, only WAKEUP_STAT, the hook line unbounded, under e9s_ll, or before
  the clear, a settle delay back in `.enter`, the before line printing the pre-clear status, the
  late read only when logged or before the CAL arming, the class without the late value, STAT2
  read from STAT.

**Build.** W=1 clean for `exynos9810-sleep.o`. Image from the code commit (`make
O=/mnt/ssd/r13-sol-out ARCH=arm64 LLVM=-18 -j2 Image`, crownlte-int14.config 31502178 unchanged):
`29f0bdde154c4ec513ca719e37b1265ca9e89b9d6d5aad2259705e8fa24a7f7e` (33808392 bytes), vmlinux
`c571844017e1473a34f57e322a2d541f7d69552179350783bf5f8f899b1e5e4f`, System.map
`cc71ae3bbb09685bdbdf514e43782baebdd98a1eae53167478e41ff8a0beeb14`. No DT change: the sleepu DTB
stays `83a66b3d6a30adf52a0997262692a369455989c6573f2fcb38e2f53bcc791687`. This build replaces
24.7's e7444f64 for r23. Build only, not run.

**Open items.** 24.6 stands, except that the residual window of 24.3 is closed. New: whether
the PMU latches anything during the window's own writes (the masks, the CAL arming). A `new bits`
or `set again` class with no wake event would point there.

## 25. r23: the wake status is set again inside the entry window (2026-11-27)

### 25.1 What r23 showed

r23 ran wakeclr-a 1c6c5ccf5 (Image 29f0bdde from cd49f611b, sleepu DTB 83a66b3d). Evidence (PC,
read-only): `tools\trial-romram-20261104\int16-sleepu-r23-run-20261126-230939\`
(`run-sheet-evidence.txt`, `serial-ready.bin`, `pstore\`, `preconditions.txt`). Wi-Fi and Bluetooth
were on (`wifi_on=1 bluetooth_on=1`). The BT driver powered the chip at 21.66 s (`power on
(BT_WAKE=1, BT_REG_ON=1)`), and nothing powered it off before the deep tries. Step 1 (s2idle 15
s): PASS, `wake irq 84 s2mps18-irq`. Step 2 (deep), in order:

- Try 1 (202 s): `UART deep suspend: UCON 0xf3c5 -> 0xf3c0 (RX/TX IRQ modes off), UINTM 0xf`,
  `108400c0.usi: USI deep stop: USI_OPTION 0x3 -> 0x4 (CLKSTOP_ON only, as 4.9), read back 0x4`,
  `deep: wake status clear: 0x0/0x0, write 0 -> 0x0/0x0, write back -> 0x0/0x0`, `Disabling
  non-boot CPUs ...` (201.973 s; the last CPU was down at 202.012 s), `exynos9810 EINT wake: PMU
  0x60c 0x0 -> 0x37eb7e39 for the sleep` (syscore, 202.017 s), then `deep: before the entry:
  0x614=0xffff00ff 0x618=0xffff00ff 0x644=0x0; WAKEUP_STAT=0x80000000/0x8 (new bits: an event
  since the clear) EINT_PEND=0x0 0x20 0x0 0x0`, `deep cycle: slept ... WAKEUP_STAT=0x80000000/0x8
  ... 0 ms`, `Resume caused by IRQ 80`, plan `RETRY: woken-before-the-alarm`.
- Try 2 (292 s): `deep: wake status clear: 0x80000001/0x8, write 0 -> 0x80000000/0x0, write back
  -> 0x80000000/0x0`, then `before the entry: ...; WAKEUP_STAT=0x80000000/0x8 (not cleared:
  read-only or held)`, 0 ms, `RETRY`.
- After each: `UART resume restoring context (changed 0x3f, UINTP=0x8 UINTSP=0x0 UINTM=0x0 -> 0xf)`,
  `UART deep resume startup (slept 1): ... UMSTAT 0x1; after the clear, before request_irq: UINTP
  0x0 UINTSP 0x4`, thaw 8 of 8, watch `failed 0`. No hang, no panic.

What this settles:

- **WAKEUP_STAT2 takes a write of 0.** STAT2 bit 3 and STAT bit 0 cleared with it (try 2), so
  the write back never had anything to clear in that word.
- **WAKEUP_STAT bit 31 is neither write-0 nor write-1-to-clear, and is not constant.** Both
  writes left it set in try 2, so it is held or read-only once set. It was 0 at the clear in try
  1, so it is not a constant either. It was set by the call in both tries.
- **The STAT2 bit 3 input was not asserted at .prepare_late in try 2.** The masks were already at
  their sleep values then: syscore resume of try 1 rewrote them (`e9s_write_sleep_masks()`). The
  register read back 0 right after the write of 0, and bit 3 was set again by the call. Something
  inside the window raised it: a step of the window, or a source that changed in it.
- **Try 1 adds the first mask write of the boot.** 6.12 writes 0x610/0x614/0x618/0x644 only at the
  CAL arming and in syscore resume, so in try 1 they went from the boot value (not logged) to the
  sleep values inside the window.
- **Bit 0 in try 2's pre-clear value** is the RTC alarm of try 1. It fired about 14.5 s after
  try 1 returned, with the phone awake, and 0x60c is 0x0 (every EINT enabled) outside a sleep
  (`PMU 0x60c back to 0x0 after the sleep`). It is not part of the problem.

### 25.2 The window, step by step (6.12)

Each step from the clear to the firmware call, in order, and whether it can raise STAT2 bit 3 or
STAT bit 31. Everything before the clear (the noirq phase: the UART and USI deep stop, the RC0 power
off, the pd-aud cycle) is behind it. Try 1 read 0/0 at the clear.

| # | Step | Where | What it writes | STAT2 bit 3 / STAT bit 31? |
|---|---|---|---|---|
| 1 | `.prepare_late`: the clear | `exynos9810-sleep.c:1321`; `suspend.c:488` | 0x600/0x640 (0 to a non-zero word) | No: it writes 0 |
| 2 | CPUs 1-7 down: `e9s_cpu_dying()` on each dying CPU (its GRP2 pending clear, `cal_cpu_disable()`, `cal_cluster_disable(1)` with CPU7), PSCI CPU_OFF, `e9s_cpu_dead()` polls the PMU (about 40 ms in r23) | `suspend.c:501`; `exynos9810-sleep.c:541`, `:669` | PMU CPU/cluster configuration, INTR_GEN GRP2 (CAL CPU sequences) | No source shows a UART, 0x600 or 0x640 write. Takes most of the window's time |
| 3 | CPU interrupts off | `suspend.c:507` | none (CPU local) | No |
| 4 | syscore suspend, in reverse registration order: this driver's (reads only), pinctrl's 0x60c install (0x0 -> 0x37eb7e39), `cpu_pm_suspend()` (CPU_PM_ENTER and the cluster notifiers: arch timer, FP/SIMD, GICv3, which acts only with the GIC security disabled), `gic_v3_suspend()` (vendor hook only), timekeeping and sched_clock. No `samsung_clk` syscore: no 9810 CMU registers one. No exynos9810-pm: its node is not in the sleepu DTB | `suspend.c:513`; `exynos9810-sleep.c:1665`, `pinctrl-exynos.c:978-1006`, `cpu_pm.c:176-190`, `irq-gic-v3.c:1555-1568`, `:1584-1589` | 0x60c (EINT wake mask), timer and GIC CPU-interface state | 0x60c masks EINTs, not STAT2. Unlikely |
| 5 | the core's final `pm_wakeup_pending()` | `suspend.c:517` | none | No |
| 6 | `.enter`: state checks, watchdog ping, wakeup check | `exynos9810-sleep.c:1363-1404` | WTCNT of the watchdog | No |
| 7 | GPIO pad snapshot (the controller clocks on, reads) | `:1415` | none (clock enables) | Unlikely |
| 8 | CAL arming: CPU0 GRP2 stale clear, the masks 0x610 0xd00f7e7e, 0x614/0x618 0xffff00ff, 0x644 0x0, IDLE_IP_MASK0-3 0xffffffff, then `cal_pm_enter(8)`: INFORM hint, save reads, `enter_sleep` (GRP2_INTR_BID_ENABLE bit 4, GRP1 clear, PMU_EVENT_INTERRUPT_ENABLE_GRP2 bit 4) | `:1188-1190`; `flexpmu_cal_system_exynos9810.h:125-129` | the masks, INTR_GEN, PMU event enable | Try 1: the first 0x644 write unmasks every STAT2 input. If 0x644 boots masked and the mask gates the latch, an input already high latches here. Try 2: same values again. No source says whether the PMU samples on a mask write |
| 9 | wakeup check, the read right before the call | `:1433-1440` | none | No |
| - | the BT chip, asynchronous: BT_WAKE held high (25.4), its TX (our RXD gpq0-0) and RTS (our CTS gpq0-3) on the UART_BT pads | - | - | Yes, if one of SPI 422's PMU inputs follows the pads (25.3) |

Neither 4.9 nor the CAL writes 0x640 in steps 2-9 (24.2). Steps 2-8 have 4.9 equivalents with the
same values: `exynos_prepare_sys_powerdown()`, the same CAL. One difference is order: 4.9 writes the
masks every suspend in syscore, 6.12 at the CAL arming. The other is that 4.9 never writes the
masks outside a suspend, while 6.12 leaves the sleep values in place after the first deep cycle.
Neither explains try 2.

### 25.3 SPI 422's two WAKEUP_STAT2 inputs

4.9 maps WAKEUP_STAT2 bits 3 **and** 4 to SPI 422, `uart@10840000` (K49
`exynos9810-crownlte_eur_open_26.dts:4884-4891`: `extra_wakeup_stat = <1600>`, `wakeup_stat4 {
irqno = <100 98 35 422 422 108>; }`). No K49 source names the two signals: not `exynos-pm.c`, the
flexpmu CAL tables, `exynos-regs-pmu.h` or the CMU/Q-channel tables. The CMU has a `UART_BT_QCH`
(`cmucal-qch.c:590`), so a clock-request (Q-channel) input exists. The candidates are the UART's
interrupt request, its Q-channel clock request, and an RXD or CTS activity detect on the alive pads.
Which bit carries which is still an inference. r20-r23 only ever showed bit 3. 4.9 entered
SYS_SLEEP with 0x644 = 0, so both inputs enabled, and slept. So at a 4.9 entry neither input was
asserted, with the USI stopped (CLKSTOP), the port shut down and BT_WAKE low.

### 25.4 Bluetooth at the entry: 4.9 vs 6.12

| | 4.9 at a suspend | 6.12 at the r23 deep entries |
|---|---|---|
| BT_REG_ON (PCAL6524 P0_7) | high while BT is on | high (BT on since 21.66 s) |
| BT_WAKE (gpg2-0, the chip's device wake) | **low**. LPM raises it only for a TX (UART `wake_peer` hook) and drops it 1 s after the last one. The `BT_bt_wake` wakelock is held while it is high and 0.5 s after, so no suspend starts with it high (K49 `bcm43xx.c:122-177`, `:240-250`) | **high**: held while the chip is powered, no LPM, libbt never drives it (at 1c6c5ccf5: `samsung-bcm43xx-bt.c:23-24`, `:299`). The chip stays awake into the sleep |
| BT_HOST_WAKE (gpa2-3) | EINT, wake-armed at BT power on (`bcm43xx.c:87`, `irq_set_irq_wake()`), edge flipped in the ISR (`:202-232`); 0x60c bit 19 clear | EINT both edges, counts only, not wake-armed (BT B1), so disabled by `suspend_device_irqs()`; 0x60c bit 19 set (0x37eb7e39) |
| UART port | `uart_suspend_port()`: stop TX, `set_mctrl(0)`, stop RX, shutdown; UCON RX/TX modes off; USI CLKSTOP (`samsung.c:2342-2375`). No RTS GPIO override: `uart@10840000` has no `samsung,rts-gpio-control` (dts:9460-9475) | the same since r22/r23 (the `UART deep suspend` and `USI deep stop` lines) |
| gpq0-0..3 (RXD, TXD, RTS, CTS) | function 2 (UART), pull-up (`uart1-bus`, `uart1-bus-rxd`, dts:268-282); alive bank, no PDN fields | the same (`exynos9810-crownlte-clocks.dtsi:319-324`) |
| gpg2-0 | output, no pull, CON_PDN 3 (previous state), PUD_PDN 0 (dts:2655-2663) | the same (`:334-340`). The held level is the difference: 0 on 4.9, 1 on 6.12 |
| gpa2-3 | function 0 (input), no pull (dts:531-537); EINT once requested | function 0xf (EINT), no pull (`:326-330`) |

So the pads match. The one 4.9 difference at the entry that touches SPI 422 is a chip held awake by
BT_WAKE (and its host wake not armed, which does not touch STAT2). The levels of RXD, CTS and
HOST_WAKE at the entry were never measured: the r24 lines below do it.

### 25.5 Prime suspect

**The BT chip, kept awake by BT_WAKE high, moving the BT UART lines while UART_BT is stopped**
(an RXD or CTS edge reaching SPI 422's PMU input). The evidence:
- It is the only 6.12-only state at the entry that touches SPI 422 (25.4).
- Try 2 shows an input change inside the window with the masks constant (25.1).
- No window step writes the UART or 0x640 (25.2).
- The chip's RTS line moves around every deep cycle: since r19 the UART's restore finds `UINTP=0x8`
  (MODEM, a CTS change) latched after SYS_SLEEP's reset.

Against it: bit 3 was set by the call in all six deep tries of r21-r23. That fits activity that is
frequent compared with the 45 ms window, or a fixed step (step 8 on try 1, or step 2). The window
line decides it. **Second suspect:** step 2 or 8 itself, which is not 4.9-different in any source.

### 25.6 Changes (wakewin-a, from 1c6c5ccf5)

- **31809196a `soc: samsung: exynos9810-sleep: log the wake status across the entry window`**
  (r24 instrumentation; reads only, all deep cycles).
  - `e9s_win_rec()`/`e9s_win_put()` (`exynos9810-sleep.c:390-408`) keep WAKEUP_STAT/STAT2 per point,
    up to 24 points, while `win_on` is set: from `.prepare_late` until syscore resume or `.wake`.
  - The points, in order: `clear` (`:1332`, the cleared value); `cpuN` after each non-boot CPU
    is down (`e9s_cpu_dead()`, `:678`, once the PMU reads it off); `syscore` (`:1674`, the first
    syscore suspend); `enter` (`:1372`, after every other syscore suspend); `pads` (`:1416`); one per
    wake mask write, named by its offset, then `idle-ip` (`:1091`, `:1095`); `cal` (`:1190`); `call`
    (`:1441`, the existing read right before the call). The `call` point also reads GPIO_ALIVE gpq0
    CON/DAT (the BT UART pads) and gpa2 DAT (bit 3: BT_HOST_WAKE).
  - `.wake` prints one line under its own log limit (16), `e9s_win_report()` (`:1571`), after
    the thaw report: `deep: wake status window (<n> points): clear <s>/<s2>[, <point> <s>/<s2>
    ...], call <s>/<s2>; at the call gpq0 CON <c> DAT <d>, gpa2 DAT <a>`. Only the first and last
    points are always printed, plus every point whose value differs from the point before it. So
    each change is named by the step after which it was first read. A cycle that ended before the
    call prints `...; no firmware call`. With 8 CPUs and 4 masks a full window has 18 points.
  - The UART's deep stop line adds `UINTP UINTSP UFSTAT UMSTAT UTRSTAT UMCON`, read after the
    UCON change with the clocks on (`samsung_tty.c:1448`, `:2684-2694`). fix2 drops UMSTAT
    (25.10).
  - DAT of a pad in its UART function: no source says whether it follows the pad, so CON is
    printed with it. 6.12's `samsung,pin-function = <2>` means CON 0x2222.
- **ecf237e03 `misc: samsung-bcm43xx-bt: BT_WAKE low across a system sleep, as 4.9`** (the
  daily fix). `.suspend` drives BT_WAKE low when this driver has powered the chip, and `.resume`
  drives it high again before user space can send (`samsung-bcm43xx-bt.c:935-970`). Off,
  bootloader and unknown states are not touched. One line per sleep (limit 16): `suspend:
  BT_REG_ON state ON, BT_WAKE 1 -> 0 (reads 0), BT_HOST_WAKE=<n>`. It gives the BT_REG_ON state
  (the driver's validated state, no I2C), the BT_WAKE read back and the host-wake level. No DT
  change, no other GPIO. BT_HOST_WAKE stays unarmed (BT B1, open). fix2 moves it to the noirq
  callbacks and deep only (25.10).
- **41e48ed52 `soc: samsung: exynos9810-sleep: TRIAL ONLY, mask SPI 422 on a deep retry`** (r24
  A/B). Only when a trial plan runs, on a deep step's second attempt (`e9s_plan_deep_retry()`,
  `:2068`). `.prepare_late` sets SPI 422's WAKEUP_STAT2 bits in WAKEUP_MASK4 before the clear
  (`e9s_trial_stat2_mask()`, `:1273`, `:1328`):
  - The bits come from the DT table, 4.9's `wakeup_stat4`: bits 3 and 4, so 0x644 0x0 -> 0x18.
  - The register is 4.9's `wakeup-mask4`, reg-offset 1604, for `extra_wakeup_stat` 1600 (dts:4884,
    4931-4934), written through the cycle's own mask path. The CAL arming writes it again
    (`e9s_write_sleep_masks(c->trial_m644)`, `:1188`).
  - Syscore resume writes the DT values (`:1914`), and `.wake` writes the DT value back for any
    ending (`e9s_trial_stat2_restore()`, `:1294`, `:1655`). fix2: the saved value (25.10).
  - Two `TRIAL ONLY (samsung,trial-sleep-plan)` warnings: `deep retry: WAKEUP_MASK4 0x644 0 ->
    0x18 for this cycle (WAKEUP_STAT2 bits 0x18 = SPI 422, the BT UART), read back 0x18; ...` and
    `WAKEUP_MASK4 0x644 back to 0, read back 0`.
  - No plan (every daily DT): nothing changes.
  - **Why it is safe for the one 15 s cycle:** only the BT UART's PMU inputs are masked. SYS_SLEEP
    resets the UART, so it cannot carry a wake across it. Its IRQ is freed at the entry, and
    BT_HOST_WAKE is not a wake source (BT B1). The cycle loses no wake 6.12 has. The RTC alarm
    (EINT gpa0-1, WAKEUP_STAT bit 0), the power key and the armed CL0 watchdog (80 s) are not
    touched.

No DT change: the sleepu DTB stays 83a66b3d, as does the daily DTB. With r24's plan, try 1
tests the BT_WAKE fix and try 2 (only if try 1 returns early) tests the fix plus the mask.

### 25.7 Tests and build

- `e9810-sleep-test.sh`: 849 checks, 0 failures. New checks:
  - the window show rule and SPI 422's bits (`e9810_win_show()`, `e9810_stat2_bits_of_spi()`);
  - the order and gating of the points the undo test cannot run (CPU, syscore, the mask and
    IDLE_IP points);
  - the window closed at syscore resume before its mask rewrite, and by `.wake`'s report after
    the thaw report;
  - the trial: the retry rule, the mask before the clear, in the arming, `(0)` at syscore
    resume, the restore after the report.
- The undo test, on top of the 71 + 21 scenarios, the note buffer, the wakeup report and the 11
  clear scenarios:
  - 7 window scenarios: r23's two shapes, with the change named at `cpu3` and at `0x644`; a bit
    that comes and goes; an abort at the core's final check; an abort in the CPU freeze; the log
    limit spent; s2idle;
  - 5 trial scenarios: the retry; an abort before syscore; not the retry; s2idle; no table.
    The mock PMU accepts the 0x644 write only before the clear or in `.wake`.
- `e9810-uart-resume-test.py` 9 (the stop line's exact text), `e9810-uart-ops-test.py` 17,
  `e9810-uart-startup-test.py` 9.
- New `e9810-bt-sleep-test.py`, 6 cases: the real callbacks in all four BT_REG_ON states, the log
  limit, a resume with nothing dropped.
- Pad restore 39, sleep watch, EINT 102: unchanged, pass.
- 27 mutants over the three changes, all caught (one first missed, `.wake` not closing the window
  after an abort in the CPU freeze; the scenario was added).
- W=1 clean for `exynos9810-sleep.o`, `samsung_tty.o`, `samsung-bcm43xx-bt.o`.
- Image from 41e48ed52 (`make O=/mnt/ssd/r13-sol-out ARCH=arm64 LLVM=-18 -j2 Image`,
  crownlte-int14.config 31502178 unchanged):
  `0a374b550b19fd8282755e9832342cfe791ea4c637867861d6397c614ca4dac9` (33808392 bytes), vmlinux
  `9df49d533317ba9caf7daa8b3c8c50bae9006ec41f99bdba65f515d54ed66772`, System.map
  `ce7f72ac62f943db0ff76592bb8278e5b0c14680b149cc85e9ef517f01838edc`. No DT change: the sleepu DTB
  stays `83a66b3d6a30adf52a0997262692a369455989c6573f2fcb38e2f53bcc791687`. Build only, not run.

### 25.8 What r24 must show

Per deep cycle, in order:
- `samsung-bcm43xx-bt bluetooth: deep suspend: BT_REG_ON state ON, BT_WAKE 1 -> 0 (reads 0),
  BT_HOST_WAKE=<n>` (fix2: noirq, after the UART line below in some orders; deep only, none on
  the s2idle step);
- `UART deep suspend: ...; UINTP .. UINTSP .. UFSTAT .. UTRSTAT .. UMCON ..` (fix2: no UMSTAT);
- `USI deep stop ... read back 0x4`;
- on try 2 only, the TRIAL ONLY mask warning;
- `deep: wake status clear: ...`;
- `deep: CPU_SUSPEND`, `deep: before the entry` (0x644 reads 0x18 on try 2);
- after the thaw, `deep: wake status window (18 points): ...`;
- on try 2, the TRIAL ONLY `back to the saved <v>` warning. `MISMATCH` on either TRIAL ONLY line
  means the mask write failed or did not read back: try 2 then does not test the mask.

After resume: Bluetooth works (`bluetooth_on`, no `hci0 ... timeout` / `command tx timeout`).
A BT failure after a sleep with BT_WAKE low is a fix failure.

| r24 | Means | Next |
|---|---|---|
| Try 1 sleeps (N near 15000 ms, `wake irq 84`). Window: STAT2 stays 0 to `call` | BT_WAKE high kept the chip's UART activity on SPI 422's input. The 4.9 state fixes it | Keep the fix. Then BT_HOST_WAKE as a wake source (4.9 armed it). No try 2 runs |
| Try 1 0 ms. The window names the same step for bit 3 in both tries (e.g. `0x644`, `cal`, `cpu7`) | That step raises it, not the BT chip (the fix stays: 4.9 parity) | Look at that step against 4.9. For `0x644` on try 2 too: the mask write itself makes the PMU sample a held input |
| Try 1 0 ms. Bit 3 at different points in different cycles | A live asynchronous source that BT_WAKE low did not stop | Read the UART stop line (UINTP/UINTSP bit 3 modem, UFSTAT RX count) and gpq0 DAT at `call` (RXD bit 0, CTS bit 3). Then the chip's RTS/TX with BT_WAKE low, or the Q-channel |
| Try 1 0 ms, try 2 (masked) sleeps to the alarm | SPI 422's STAT2 inputs are what end SYS_SLEEP; bit 31 does not | Remove the source; the mask is not a daily answer (it would need 4.9's BT wake path first) |
| Try 2 masked, still 0 ms, bit 3 still latched | The mask does not gate the latch, and STAT2 or bit 31 still ends the sleep | Bit 31's step in the window line |
| Try 2 masked, still 0 ms, bit 3 not latched | STAT2 was not the cause | Bit 31 (its step), or a source that does not latch before the call (the resume status) |
| Bit 31 at a fixed step (also with bit 3 gone) | That step sets bit 31 | Compare it with 4.9, where 0x610 masks bit 31 too |
| Nothing changes from `clear` to `call` and still 0 ms | The status at the call is not the cause | The PMU's own sequence. Out of reach of the kernel log |

Not a fault: no window line for s2idle, or once its limit is spent. A cycle that ends before the call
prints `no firmware call`. Step 1 (s2idle) shows no BT (fix2), UART, USI, clear or window lines.

The plan's verdict for a deep step that sleeps to its 15 s alarm reads `INCONCLUSIVE:
watchdog-not-tested`: the alarm ends the sleep before the armed 80 s watchdog could fire. That is
expected here. r24's question is answered by the slept duration (`N` near 15000 ms rather than 0
ms) and the wake irq (84, the RTC alarm), not by the verdict word.

### 25.9 Open items

- Which signal each of SPI 422's WAKEUP_STAT2 bits 3 and 4 carries, and what WAKEUP_STAT bit 31
  is. r24's window line names the step; the A/B shows whether STAT2 is what ends SYS_SLEEP.
- BT_HOST_WAKE (gpa2-3) is not a wake source (BT B1). 4.9 armed it at BT power on. With BT_WAKE
  now low in a sleep, the chip signals pending data only through it. Data waits for the next
  wake, as before.
- The boot value of 0x610/0x614/0x618/0x644 before the first deep cycle (not logged; only try 1
  can see its effect).
- Carried from 24.6: the I2C-mode USIs with `samsung,clkreq-on`, USI_OPTION bit 0, the `5 banks
  with output DAT not read back` line, UINTSP 0x4 after the clear, the two SPI chip selects
  without a power-down state, TX bytes at deep entry for a wake-enabled tty, a UART console behind
  a 9810 USI.
- **Next BT item, kept out of r24 on purpose:** arm BT_HOST_WAKE (gpa2-3) as a deep wake source,
  as 4.9 did at BT power on. r24 isolates the BT_WAKE result first. Until then BT data that
  arrives in a deep sleep waits for the next wake.

### 25.10 fix2 (Sol R1)

Sol R1 asked for changes (two HIGH NORMAL, three LOW). One commit per driver on wakewin-a, on top
of cfacf5b64, then this section.

- **R1-1, R1-2 (BT_WAKE timing and s2idle).** ecf237e03 lowered BT_WAKE at `.suspend`. That could
  run before ttySAC1's `uart_suspend_port()` drained TX, and with BT_WAKE low the chip may drop
  CTS, so the drain times out with a truncated HCI packet. On resume the UART's `.resume` could
  restart queued TX before BT_WAKE was high again. No device link orders the two: crownlte's BT
  uses a userspace tty, not serdev. In s2idle a wake-enabled ttySAC1 RX wake would be lost once
  BT_WAKE fell, because host wake is not armed on 6.12 (4.9 paired BT_WAKE low with its wakelocks
  and an armed host-wake IRQ).
  - Now `.suspend_noirq` lowers BT_WAKE and `.resume_noirq` raises it
    (`samsung-bcm43xx-bt.c:950-990`). Every device's `.suspend` has run before the first noirq
    callback, the UART drain included, and no device's `.resume` (`uart_resume_port()`) runs
    before every noirq resume has.
  - Deep only. `pm_suspend_target_state == PM_SUSPEND_MEM` is read at suspend time, as the UART
    and sleep code in this series do (`:954`). In s2idle the callbacks write nothing, print
    nothing and take no lock, so s2idle is as it was before wakewin-a. In deep, SYS_SLEEP resets
    the UART, so it cannot take a wake across the sleep anyway.
  - The ordering against the UART's own noirq steps does not matter. The two are unrelated
    platform devices, so their noirq order is the dpm list order. `exynos9810_uart_suspend_noirq()`
    only masks, stops and saves UART registers, and `s3c24xx_serial_resume_noirq()` only restores
    them. Neither reads the BT lines, and device IRQs stay off until `resume_device_irqs()`, after
    every noirq resume (`drivers/base/power/main.c:867`). The chip reacts to BT_WAKE on its own
    timing, which neither order controls.
  - The sleep driver's `.prepare_late` (the wake status clear, the window) runs after
    `dpm_suspend_noirq()`, and `.wake` runs before `dpm_resume_noirq()` (`kernel/power/suspend.c:479`,
    `:488`, `:547-548`). So BT_WAKE is low over the whole window that r24 measures.
  - The GPIO write is safe in noirq. `samsung_gpio_set()` is an MMIO read-modify-write of DAT
    under the bank's raw spinlock, with the optional pclk `clk_enable()`
    (`pinctrl-samsung.c:577-593`). Noirq callbacks run in process context, so the driver mutex
    is fine. The pinctrl's own save and restore run at late/early
    (`pinctrl-samsung.c:2035`), outside both callbacks. Its suspend_late snapshot keeps BT_WAKE
    1, which is what resume_noirq has already written back if the early restore uses it. The
    deep pad snapshot runs in `.enter`, so it records BT_WAKE 0 and the syscore restore keeps it
    low until resume_noirq.
  - Test: `e9810-bt-sleep-test.py`, 9 cases. It checks that the pm ops hold only the noirq pair
    and covers deep in all four BT_REG_ON states, the log limit, a resume with nothing dropped,
    s2idle (no write, no line, no lock), an aborted deep suspend (balanced) followed by s2idle,
    and BT powered off in both modes.
- **R1-3 (trial mask restore).** If try 1 ended before the CAL arming wrote the masks, and the boot
  0x644 differed from the DT value, `.wake` would write the DT value instead of the register's
  previous value. `e9s_trial_stat2_mask()` now saves 0x644 before its write, and `.wake` writes
  that saved value back on every path (`exynos9810-sleep.c:1278-1316`, `:1666`). Syscore resume
  still writes the DT values in between (`:1925`).
  - Both TRIAL ONLY lines report the write's return value (`pmu_wr()` returns the
    `regmap_write()` result, `:381`) and the read back, with `MISMATCH` when either is off. That
    is one line each, no retry.
  - Undo test: 4 more trial scenarios (9 in all): another value before the mask, with an abort
    before the arming and with a full cycle (saved value back both times); a failed write both
    ways; a bit that does not read back.
- **R1-4 (UMSTAT read).** Reading UMSTAT may consume the CTS delta latch. The UART stop line no
  longer reads it (`samsung_tty.c:1450-1453`, `:2696`). UINTP/UINTSP bit 3 already show a modem
  interrupt. The resume diagnostic's UMSTAT read is older (23.7) and is kept.
  `e9810-uart-resume-test.py` fails on any UMSTAT read in the stop. The other window reads stay.
  They are a few MMIO reads per point, so they shift the sampling slightly, and a step's name
  in the window line means "first read after", not "caused by".
- **R1-5 (verdict).** 25.8 now says that a 15 s alarm with the 80 s watchdog gives `INCONCLUSIVE:
  watchdog-not-tested`, and that the duration and wake irq answer r24's question.

Tests: `e9810-sleep-test.sh` 849 checks, the undo test (trial 9), BT sleep 9, UART resume 9 / ops
17 / startup 9, pad restore 39, EINT 102, sleep watch, loglimit, sleepu plan: all pass. 15 mutants
over the three fixes, all caught. W=1 clean for the three objects. Image from 6c5a69dd2 (config
31502178 unchanged): `d7b4f07725d8cffae9733af4a2e01c0d5d3e94b4cbe076dbe423ad17e7861b7e` (33808392
bytes), vmlinux `5b23ed9624eb20e10e889845e088941dfec58fd133d726474996cd8aa7abeb89`, System.map
`f785cf5a86f1898f1aea037120c701b8e1849df6114194d2169d2b868093e937`. No DT change: the sleepu DTB
stays 83a66b3d. Build only, not run.

## 26. r24: the first real SYS_SLEEP never came back (2026-11-27)

### 26.1 What r24 showed

r24 ran wakewin-a: Image d7b4f077 from 6c5a69dd2, sleepu DTB 83a66b3d. The evidence is on the PC, read only, in
`tools\trial-romram-20261104\int16-sleepu-r24-run-20261127-002516\`: `pstore\pmsg-ramoops-0`,
`run-sheet-evidence.txt` and `hang-state.txt`.

- Step 1 (s2idle 15 s): PASS, `suspended 14770 ms ... wake irq 84 s2mps18-irq`.
- Step 2, try 1 (deep). The console ring holds, in order:
  - `deep request: deep allowed` (202.736 s);
  - BT `BT_WAKE 1 -> 0 (reads 0)`;
  - `UART deep suspend: UCON 0xf3c5 -> 0xf3c0`;
  - `USI deep stop ... read back 0x4`;
  - `deep: wake status clear: 0x0/0x0, ...`;
  - the RTC alarm (+15 s);
  - `PMIC IRQ wake armed for this suspend #2 (irq 84, gpa0-1)`;
  - `s3c2410-wdt ... suspend: kept armed, timeout 80 s, WTCON 0xf739`;
  - the CPU freeze;
  - from pinctrl's syscore suspend at 202.879 s, `exynos9810 EINT wake: PMU 0x60c 0x0 -> 0x37eb7e39`
    and the filter line. The filter line is cut at 159 characters by its own 160-byte buffer
    (`pinctrl-exynos.c` `exynos9810_flt_log()`), not by a lost write.
- Nothing came after that line:
  - no `Enabling non-boot CPUs ...`, no thaw line, no note;
  - no CL0 reset in 80 s, no RTC wake at 15 s, no watch or PID1 return.

  The phone stayed dark for about 19 minutes. Then the owner pressed Power and, if needed, Power + Vol
  Down; which one worked is not known. The next boot read `RPON`, `sec_debug.rst_stat=0x20000000`.
  Every trial return reads that (the shim's SWRESET bounce), so it says nothing about the cause. There is
  no new dmesg record.
- The silence after the filter line is by design. Syscore and `.enter` lines are notes, printed only at
  the first thaw CPU_ON (section 18), so the ring alone cannot place the stop.
- r12 to r23 never reached SYS_SLEEP. Every deep try came back from the firmware at once (psci 0, 0 ms;
  in r22 and r23 because WAKEUP_STAT was already latched). BT_WAKE low removed that (25.5). r24's try 1
  is the first deep try that entered SYS_SLEEP for real. Before r24 the power-down, the wake and the
  cold CPU0 resume had never run on 6.12.

### 26.2 Where it stopped: ranked

**(b) SYS_SLEEP was entered, and the wake never completed. Most likely.**

- The CL0 watchdog lost power or its clock, which is what SYS_SLEEP's TOP power-down does.
  - It was armed for 80 s and pinged in `.enter` (`exynos9810-sleep.c:1446-1452`).
  - It resets a SoC that is awake: r16 (`Enabling non-boot CPUs`, then the CL0 reset) and the panic
    routes (5 of 5).
  - In 19 minutes it never fired.
  - 4.9 agrees. Its watchdog syscore resume rewrites WTDAT, WTCNT and WTCON and unmasks the PMU routing
    after every sleep (K49 `drivers/watchdog/s3c2410_wdt.c:1051-1085`), because the block comes back
    reset.
  - F5 of 11.4 did not happen.
- No source woke the phone. The RTC alarm (+15 s) did not, and probably neither did the owner's tap of
  Power. At the register level both wake inputs match 4.9:
  - Both are EINTs: gpa0-1 is the PMIC, gpa2-4 is the power key (required bits 0x100002).
  - Both are wake-enabled in the 0x60c value that pinctrl installed: 0x37eb7e39, bits 1 and 20 clear.
  - 0x610 (0xd00f7e7e, bit 0 EINT unmasked) equals 4.9's `wakeup-mask` for mode 8 (3490676350, K49
    dts:4916-4919).
  - The PMIC line is level-low on both kernels: 6.12 sleepu DTB `interrupts-extended = <... 0x01
    0x08>`; K49 `s2mps18_irq.c:310-311` (IRQF_TRIGGER_LOW).
  - Step 1 proved the alarm path. The alive filter is set to analog, as 4.9 does for sleep.
- What is left of (b) is below the kernel: the PMU/APM sequence that brings the SoC back (TCXO, the PMIC
  rails over SPEEDY, CPU0's reset release). Or a power-down sequence that never finished and is stuck
  before the wake check, such as an LPI or Q-channel that never answered.
- The tables are not the difference.
  - Both kernels run `pmucal_lpm_init`, which sets RESET_LPI_TIMEOUT (PMU 0x420): `cal_if_init` ->
    `pmucal_system_init` (K49 `cal-if.c:408`, 6.12 `cal-if.c:526`).
  - The `flexpmu_cal_system_exynos9810.h` tables are byte-identical in both trees.
- Two things differ from 4.9 and could matter to the APM. No source shows that either does.
  - The CP: 4.9 sleeps with the modem running and checks it (`exynos_check_cp_status()`, K49
    `exynos-pm.c:293`). 6.12 never boots it.
  - The ACPM channels 3/8/9/10, which 6.12 quarantines.
- The crumbs (26.5) separate (b) from (c).

**(c) The phone woke, and the resume died before the first console line. Possible, not excluded.**

- The first printk after a return is the core's `Enabling non-boot CPUs ...`
  (`kernel/power/suspend.c:538-544`, `kernel/cpu.c:1973`).
- Before that line come EL3's warm boot, `cpu_resume`, `__cpu_suspend_exit`, the rest of `.enter`,
  all of syscore resume, and then `arch_suspend_enable_irqs()`.
- CL0 covered none of that: the block came back reset. Until deepret-a, 6.12 re-armed it only in the
  device `.resume` (`s3c2410_wdt.c:2720-2735`), and the syscore ping returns -EIO on a stopped block
  (`s3c2410_wdt.c:1680-1688`). A hang after the wake was therefore silent too, unlike on 4.9 (above).
- The kernel half of the warm path is proven: C2 power-down and resume through `cpu_resume` on CPU1
  and the big cores (q22b, q44). The EL3 half after a system power-down is the firmware's, the same
  as on 4.9.
- One ordering differs from 4.9. The syscore list runs in registration order.
  - 4.9's exynos-pm registers at `arch_initcall` (K49 `exynos-pm.c:626`, `:640`). Its CAL exit (pad
    retention release, bus DRCG) therefore runs before timekeeping, sched_clock and the clockevents
    (`timekeeping.c:1812-1815`, device_initcall).
  - 6.12's sleep driver registers at probe (`exynos9810-sleep.c:2639`), so its CAL exit runs last,
    after:
    - cpu_pm (GIC-400 distributor restore);
    - timekeeping;
    - the MCT broadcast's `tick_resume` (`mct_set_state_shutdown()`, an MCT G_TCON write with a
      bounded WSTAT poll);
    - pinctrl.
  - DRCG is off before the CAL exit, so TOP clocks run ungated.
  - No access in that list is known to hang. It is the one ordering 4.9 did not have.
- The MCT FRC is not specific to 6.12.
  - Mainline 6282edb72bed says Exynos's arch timer counter needs the MCT started.
  - 4.9 with ARM_ARCH_TIMER registers no MCT clocksource, so nothing restarts the FRC after a sleep
    (K49 `exynos_mct.c:244-261`).
  - The udelays in 4.9's CAL resume work, so on both kernels the counter survives or the firmware
    restarts it.
  - The crumbs log CNTPCT before and after the call (`dt=`).

**(a) A stall after 202.879 s and before the SMC. Least likely.**

- Everything after the filter line ran in r23 and returned: the rest of syscore suspend, `.enter`'s
  checks and its watchdog ping, the pad snapshot, the CAL arming and the window reads. r24 ran the same
  code plus wakewin-a's reads (`e9s_win_rec()` and three alive-GPIO reads).
- A stall there happens with TOP powered. The CL0 watchdog, armed and pinged in `.enter`, would then
  reset the phone within 80 s, as in r16. r24 got no reset in 19 minutes.
- The only stall the watchdog could miss is the PMU's own power-down sequence stopping half-way, and
  that is (b).

### 26.3 The entry handshake, 4.9 against 6.12

| Field | 4.9 (K49) | 6.12 (deepret-a) |
|---|---|---|
| Call path | `exynos_pm_enter()` -> `arm_cpuidle_suspend(133)` (`exynos-pm.c:368`) -> `psci_cpu_suspend_enter()` -> `cpu_suspend(133, psci_suspend_customized_finisher)` (`firmware/psci.c:475-487`) | `e9s_enter()` -> `cpu_suspend(0, e9s_finisher)` (`exynos9810-sleep.c:1531`) |
| Function | PSCI CPU_SUSPEND, `method = "smc"` | 0xc4000001, checked against the DT and `psci_ops` at probe (`:112`, `:2492-2501`) |
| power_state | 0x03000000: `PSCI_SYSTEM_SLEEP`, index 133 -> `psci_power_state_pack(0, 0, 3)` (`include/linux/psci.h:20-26`, `firmware/psci.c:446-472`; DT `suspend_psci_idx = <133>`, dts:4879) | 0x03000000 (`:113`, DT `samsung,sleep-psci-state`) |
| Entry point | `virt_to_phys(cpu_resume)` (`firmware/psci.c:472`) | `__pa_symbol(cpu_resume)` (`:1402`) |
| Context ID | 0 (`invoke_psci_fn(fn, state, entry, 0)`) | 0 (`__psci_cpu_suspend`) |
| Finisher argument | 133 (EL3 does not use it) | 0 (EL3 does not use it) |
| CAL | `cal_pm_enter(8)` in syscore suspend (`exynos-powermode.c:646-668`) | `cal_pm_enter(8)` in `.enter` after every check (`:1195`); the table files are identical |
| Masks | 0x60c from `exynos_get_eint_wake_mask()`; 0x610/0x614/0x618/0x644 from DT mode 8; IDLE_IP (`exynos-powermode.c:633-656`) | 0x60c from pinctrl's syscore; the same four values and IDLE_IP 0xffffffff (`e9s_write_sleep_masks()`, `:1194`) |
| CPU INFORM | `CPU_INFORM_SLEEP` (4), written by the CAL | the same, read back (17) |
| Resume address register | none: neither exynos-pm nor the CAL writes one. After the return 4.9 reads `FLEXPMU_INFORM` (0x880), for debug only (`exynos-pm.c:38`, `:383`, `:644`) | none; the `back` crumb now records 0x880 |
| After the return | `exynos_wakeup_sys_powerdown()`: `cal_pm_exit()` or `cal_pm_earlywakeup()` (`exynos-powermode.c:673-688`), early in syscore resume (arch_initcall) | the same CAL calls, last in syscore resume (`:1972`), then the CPU0 core-on with its read back, the routing and the ping (`:1998-1999`) |
| CL0 across the sleep | syscore suspend pets and saves; syscore resume rewrites WTDAT/WTCNT/WTCON and unmasks (`s3c2410_wdt.c:1036-1085`) | kept armed (80 s in the trial); now re-armed at the return (26.5); routing and ping in syscore resume; the run-time timeout restored at the device resume |

Every field that reaches the firmware is the same: the function, power_state, entry point and
context, the CAL sequence and the masks. No 4.9 step writes a resume address or a PMU INFORM that the
firmware reads. The differences are all on the kernel side, after the return:
- the syscore order (26.2 (c));
- the CL0 re-arm, which 6.12 did only at the device resume.

fix2 (26.9): `.enter` now runs the CAL exit, and then the CL0 re-arm, right after the return,
before every syscore resume. The order after the return is 4.9's again.

### 26.4 Ending a dead SYS_SLEEP without the owner

| Option | What it ends | Writes | Status |
|---|---|---|---|
| CL0 watchdog across SYS_SLEEP | Nothing. The block is powered down: r24 shows it, and 4.9 rewrites it after every sleep. | - | Not possible |
| A PMU or APM sleep timeout | No such timeout exists in the sources. The K49 PMU/CAL tables have only RESET_LPI_TIMEOUT (0x420) and the TCXO/EXT_REGULATOR wake durations (`pmucal_lpm_init`), and no wake timer. The APM watchdog belongs to the firmware. | - | Not available |
| **CL0 re-armed at the first instruction after the return** (deepret-a) | (c). Any hang from the return to the device resume now ends in a CL0 reset at the kept-armed count, then the shim's bounce to Lineage. | CL0 WTDAT/WTCNT/WTCON and the PMU routing bits (0x408/0x40c bit 24), with the values the suspend loaded (4.9 parity) | Implemented, 26.5 |
| **The SoC RTC alarm as a second wake input** (TRIAL ONLY) | (b), but only if the EINT/PMIC path is what failed: this wake does not use gpa0 or the PMIC. | The alive-domain SoC RTC alarm (`rtc@141E0000`, `samsung,exynos8-rtc`, SPI 31; K49 dts:9431-9435), 5 s or more after the plan's PMIC RTC alarm (+20 s for a 15 s step). 0x610 bit 1 (RTC_ALARM, K49 `wakeup_stat_irqno[1]` = 31) cleared for that one cycle; 4.9 masks it in mode 8. No PMIC, charger, firmware or NVM write. | Implemented, 26.8. Proven awake only (S1b); in SYS_SLEEP it is unproven, and two s1c real-sleep tries with it went dark (26.8.1). |
| A PMIC-side reset | The only timer-free one is the manual reset (MRSTB) the owner already does. The K49 S2MPS18 sources have no watchdog or timed-reset register (`s2mps18-private.h`: PWRONSRC 0x10, OFFSRC 0x11, CTRL1 0x14, CTRL2 0x15, RTC alarms 0 and 1). WTSR and SMPL only set what follows a manual reset or a brown-out. ALARM1 power-on (`rtc-s2mps18.c:540-575`, `RTC_WAKE_MASK` in RTC UPDATE) only powers on a phone that is off. | - | No PMIC gate to ask the owner for: none would end SYS_SLEEP |

If the APM never runs the wake sequence (b), nothing found here ends it, in the kernel or in the PMIC.
Only the owner's Power + Vol Down does. Deep trials stay **attended** until the crumbs show whether
it is (b) or (c).

### 26.5 deepret-a: crumbs and the CL0 re-arm

**Crumbs (TRIAL ONLY).**

- `pstore_console_crumb()` (`fs/pstore/platform.c:423`) appends a line to the pstore console
  record the way `pstore_console_write()` does. The line goes through the backend's write and the
  zone's raw spinlock, without printk, the console lock or any other console.
- The sleep driver's `e9s_crumb()` (`exynos9810-sleep.c:1374`) writes one line per step, then
  `mb()`. Its first check is `e9s_plan_running()`, so it writes only while a trial plan runs;
  daily DTs never write one.
- Each line reads `crumb: deep <deep request #> <step> cnt=<CNTPCT hex> <fields>`. There are at most
  8 lines per cycle (9 with 26.8's `rtc` crumb), each under 192 bytes.
- The record is 6.12's console zone: ramoops at `@fed10000`, console 16 KB, write-combined.
  - It survives SYS_SLEEP, because DRAM stays in self-refresh.
  - It survives the owner's forced restart, as the r17 and r24 tails show.
  - On the next normal boot 4.9 reads it, read only, as `/sys/fs/pstore/pmsg-ramoops-0`, and
    `pull-pstore.sh` already copies it.
- The PMU INFORM registers are not used: a Power + Vol Down is a PMIC cold cycle that clears them
  (sboot RE: `roadmap/forced-reset-boot-selection.md`, PINRESET), and sboot owns INFORM2/3.

fix2 (26.9) changed the steps after the return; the table below is the r24-review order. 26.9.4
has the current one, 26.7 its reading.

| Step | Where | Fields | If it is the last crumb, the stop is in |
|---|---|---|---|
| `enter` | start of `.enter` (`:1421`) | - | `.enter` checks, pad snapshot, CAL arming (pinctrl's line came before `enter`) |
| `smc` | right before the CNTPCT read and `cpu_suspend()` (`:1527`) | 0x60c, 0x610, WAKEUP_STAT/2 at the call, INFORM0, CL0 timeout | **the firmware call, which never returned.** That is (b), or a death in EL3 or in `cpu_resume` before any C code |
| `back` | the first code after the return (`:1540`) | ret, the PSCI ret, smc, the ticks across the call (`dt`), WAKEUP_STAT/2 raw (the wake source), INFORM0, FLEXPMU_INFORM 0x880 | the CL0 re-arm (`deep_return`) |
| `wdt` | after the re-arm (`:1547`); only when CL0 is armed | the `deep_return` result, and the WTCON found (a reset value or not) | **the syscore resumes before the sleep driver's** (cpu_pm/GIC, timekeeping, MCT broadcast, sched_clock, pinctrl). The re-armed CL0 then resets |
| `sys` | start of the sleep driver's syscore resume (`:1920`) | - | the pad restore |
| `pads` | after the pad restore (`:1969`) | banks restored and saved, ok | the CAL exit (retention release, DRCG) |
| `cal` | after `cal_pm_exit()` or `cal_pm_earlywakeup()` (`:1974`) | which one, ret | the rest of syscore resume (CPU0 disarm, routing, ping) |
| `done` | end of syscore resume (`:2005`) | the CPU0 disarm result | nothing: printk resumes with `Enabling non-boot CPUs ...` |

An early return (the r12-r23 kind) writes all eight crumbs with `dt` near 0. The window and cycle
lines follow as before.

**The CL0 re-arm (daily and trial).**

- `s3c2410wdt_crownlte_deep_return()` (`s3c2410_wdt.c:1709`) runs in `.enter` right after the
  `back` crumb, for a deep cycle that made the SMC with CL0 armed (`:1546`).
- Under `wdt->lock` it compares WTCON's timing, enable, reset and interrupt bits, and WTDAT, with
  the kept-armed setup. If they differ, the block was reset, and it:
  - writes the PMU routing first (`s3c2410wdt_route_direct()`);
  - writes WTDAT, WTCNT and WTCON as the suspend loaded them;
  - re-checks the recovery.
- It writes nothing in three cases:
  - The counter still runs as set up (an early return). It is not reloaded.
  - No kept-armed suspend is in progress (-EPERM).
  - The sleep watch's recovery owns CL0, or no reload is allowed any more (-EBUSY). The device resume
    handles both, as before.
- The device `.resume` then finds the counter running and goes back to the run-time timeout.
- A note prints at the first CPU_ON: `deep: CL0 watchdog after the firmware return: WTCON <v>,
  lost in SYS_SLEEP, re-armed with the suspend's setup`. In the -EBUSY case the note is an error.
- This is 4.9's syscore resume restore (26.3), moved to the earliest point.

### 26.6 Tests and build

- `e9810-sleep-test.sh`: 849 checks, the undo groups unchanged, plus 10 crumb scenarios:
  - a real sleep: all 8 crumbs in order, `smc` before the SMC and `back` and later after it, one
    re-arm after the SMC, the lost-block note;
  - an early return (no note);
  - -EBUSY (an error note);
  - CL0 not armed;
  - no plan, and the plan done;
  - a refusal (`enter` only);
  - no firmware call;
  - no pstore;
  - an over-long line.

  New structure checks:
  - The plan gate is the first statement, and `mb()` follows the write.
  - In `.enter` the order is `smc`, the CNTPCT read, `cpu_suspend`, the CNTPCT read, `back`, the
    re-arm, the no-SMC branch.
  - `e9s_crumb` joins the no-printk list.

  11 mutants: the plan gate, `mb()`, the re-arm conditions, the `sys` crumb, the note, routing, the
  format and the newline. 10 are caught; the mock cannot see the note's error level.
- `crownlte-wdt-rearm-test.py`: 200475 checks, 8 new model scenarios, mutants 55 of 55 (6 new). The
  new scenarios:
  - a block lost: the same setup comes back, reset at 60 s;
  - then the device resume: 30 s;
  - a block kept: nothing written, no extension;
  - no kept-armed suspend;
  - the recovery finished, or only published;
  - the final stop;
  - no instance.
- Unchanged and passing: pad restore 39, EINT 102, loglimit, sleep watch, sleepu plan, BT sleep 9,
  UART resume 9.
- W=1 clean: `exynos9810-sleep.o`, `s3c2410_wdt.o`, `fs/pstore/platform.o`.
- Image from deepret-a (`make O=/mnt/ssd/r13-sol-out ARCH=arm64 LLVM=-18 -j2 Image`, config
  31502178 unchanged):
  - Image `2b4941322cec07f0b172b6d0764a0c502165f51cfa1f7b054a1bc104d88922bd` (33808392 bytes);
  - vmlinux `3156ee04614bbf000f800d47bf0d4021bca3447ee5ca23e1f66628c4274ab178`;
  - System.map `4fb26d3d40b3ab7ccd1c42f2a3dfd4a5ed70e6279462563f7ab9fd34ab64e40e`.
- No DT change: the sleepu DTB stays 83a66b3d. Build only, not run.

### 26.7 What an attended r25 must show

- **Run it attended**, with the owner ready for Power + Vol Down (11.5). With the same plan, in case
  (b) try 1 will probably not return by itself.
- After any forced restart, read these first, read only:
  - `pmsg-ramoops-0` (the crumbs);
  - `/proc/last_kmsg`, the lines `PMIC_PWRONSRC` and `PWRONSRC in PARAM`. 0x08 MRST means the key
    combination did it; 0x01 PWRON means the Power key (r17 read `0x08 MRST`).
- The owner notes which press worked.

fix2 (Sol R1-5, 26.9) rewrote the tables below for the fix2 crumb order (26.9.4): `enter`,
`smc`, then after the return `ret`, `back` (trial only), `pads`, `cal`, `wdt` (CL0 armed only),
`sys`, `rtc` (AP RTC armed only), `done`. The r24 Image's tables overstated three things: `smc`
is written before `cpu_suspend()`, not at the SMC; a last `back` left the CL0 helper in scope; and
bit 0 means "an EINT", not "the PMIC RTC". fix3 (Sol R2, 26.10) adds `dat` after `cal` (the end of
the CAL exit, after the outputs' DAT retry). It also corrects three readings: `ret`'s `dt` is not
the sleep; a last `cal` is the DAT retry; and a `wdt` that is not 1 or 0 predicts no self-reset.
fix4 (Sol R3, 26.11) splits `dat` from the AP RTC read: `dat` now says whether the read follows
(`aprtc=read` or `skip`), and the new `tick` crumb carries the read with RTCCON's TICCKSEL. It
also says that a `wdt` of -5 or -16 does not guarantee a self-reset, rather than "dark".

| Last crumb | Means | Next |
|---|---|---|
| `enter` | `.enter` stalled before the call (its checks, the pad snapshot, the CAL arming), and the armed, pinged CL0 did not reset | This contradicts 26.2 (a) and (b): check the CL0 route |
| `smc` | The stop is after the `smc` crumb and before the first C line after the return. That covers the rest of `.enter` before the call (the CNTPCT read, `cpu_suspend()` saving the context: both ran in every r12-r23 cycle), the firmware (SYS_SLEEP never woken, or woken and dead in EL3) and `cpu_resume` before C. With the 26.8 AP RTC armed too, neither wake brought it back to C. CL0 does not run across SYS_SLEEP (26.4), so there is no self-reset either way | The APM/PMU side: the CP state and the quarantined ACPM channels against 4.9 (26.8.4). The crumbs cannot split this further |
| `ret`, on a trial | Back in C. `dt` is CNTPCT across the call, **not the sleep**: the trial DT has `arm,no-tick-in-suspend`, so the counter is not assumed to count in SYS_SLEEP (`dt` reads short, maybe near 0). The `back` crumb's four PMU reads (WAKEUP_STAT/2, INFORM, 0x880) did not finish | Unlikely: the CAL exit's first writes go to the same PMU |
| `back` | Back in C; `stat` is the earliest wake status read after the return. The stop is in the wake status read (PMU, ALIVE EINT_PEND) or the pad restore (the FSYS0/FSYS1/PERIC0/PERIC1 GPIO registers and their clocks). CL0 is not re-armed yet (4.9's order, 26.9.2): **dark, no self-reset** | The pad restore against 4.9's pinctrl syscore restore (20.1) |
| `pads` | The CAL exit or earlywakeup hangs: the retention release, DRCG, the save-list restore (26.9.2). Dark, no self-reset | The CAL tables are identical to 4.9's: the APM side, or a block's register that does not answer |
| `cal` | The CAL exit returned (`exit=<ret>`). With `retry=N` (N > 0): **the outputs' DAT retry hangs** (`samsung_pinctrl_sys_sleep_dat_retry()`, `exynos9810-sleep.c:1835`: the N banks' GPIO registers and clocks after the retention release). With `retry=0` no retry runs and no register access comes before `dat` (fix4): not expected. Dark, no self-reset | The GPIO controller of the banks in the pads note (20.8) |
| `dat` with `aprtc=read` | **The AP RTC tick read hangs** (CURTICCNT, `exynos9810-sleep.c:1858`; only with the AP RTC armed and `cal` 0): its APB clock did not come back. Dark, no self-reset | CMU_APM's APBIF_RTC (26.8.1) |
| `dat` with `aprtc=skip`, or `tick`, with CL0 armed | The CL0 re-arm hangs (`s3c2410wdt_crownlte_deep_return()`, its proof waits at most 50 ms for one WTCNT tick). Dark | The CMU_PERIS restore (QCH_CON_WDT_CLUSTER0) in `cal`'s ret |
| `wdt` (or `dat` with `aprtc=skip`, or `tick`, with CL0 not armed) | A syscore resume before ours hangs: cpu_pm (GIC CPU interface, arch timer), timekeeping (the MCT broadcast's `tick_resume`), sched_clock, irq_pm, pinctrl's EINT wake. A self-reset within the count (80 s) and the shim's bounce are expected if `wdt` shows `deep_return=1` or `0` (a proven watchdog). With `-5` or `-16` no watchdog is proven: **a self-reset is not guaranteed** (it can still come: the `deep_return` table). With no `wdt` (CL0 not armed): dark | Bisect that group. They now run after the CAL exit, as on 4.9 |
| `sys` | Our syscore resume hangs before the AP RTC take-back or, without it, in the masks, the CPU0 disarm, the routing or the ping. Self-reset expected after `wdt deep_return=1` or `0`, not guaranteed after `-5` or `-16`; dark without `wdt` | - |
| `rtc` | The masks, the CPU0 disarm, the routing, the ping or the wakeup report hang. Self-reset expected after `wdt deep_return=1` or `0`, not guaranteed after `-5` or `-16`; dark without `wdt` | - |
| `done`, then `Enabling non-boot CPUs ...` and the usual thaw lines | The resume works. Any later stop is in the thaw or the device resume, and both print | Read the thaw lines (F11-F13) and the device lines as usual |

The `wdt` crumb (`deep_return=<r> found=<WTCON before> wtcon=<after> cnt=<a>-><b>/<us>us
pmu=<0x408>/<0x40c>`):

| `deep_return` | Means |
|---|---|
| 1 | CL0 was re-armed (lost in SYS_SLEEP, as expected: `found` near 0x8021) and its proof holds: `cnt` goes down, `pmu` shows bit 24 clear in both. A later hang self-resets |
| 0, after a sleep of seconds (`suspended`, AP RTC ticks) | The block kept its setup across SYS_SLEEP and was proven counting with its reset routed: 26.2 (b)'s CL0 argument is wrong, re-read r24. A later hang self-resets |
| -5 | Re-armed but not proven: `cnt` did not move (no counter clock) or `pmu` shows the reset disabled or masked. **No proven watchdog: a self-reset is not guaranteed.** The re-arm stays, so with `cnt` stuck a reset still comes at the count if the counter clock returns later (`crownlte-wdt-rearm-test.py:829`); with the reset disabled or masked in `pmu`, none comes. The note at the first CPU_ON is an error |
| -16 | The sleep watch's recovery owns CL0, or no reload is allowed (an error note). **No proven watchdog here: a self-reset is not guaranteed.** If the recovery had already re-armed CL0 (its own note), that re-arm stays and can reset (`crownlte-wdt-rearm-test.py:860`); with no reload allowed, none is expected |

The sleep length (fix3, Sol R2-2). `ret`'s `dt` is not it (above). Use, in this order:
- the plan line's `suspended <ms>`: boottime minus monotonic across the suspend, the sleep time
  timekeeping injected from the S2MPS18 RTC (rtc0) at resume;
- with the AP RTC armed and its APB clock back (`cal exit=0` or `earlywakeup=0`): the `tick`
  crumb (fix4) `aprtc=+<hex> ticcksel=<n>`, the AP RTC ticks since the arming. `ticcksel` is
  RTCCON's TICCKSEL at the arming (this phone read 0x140: 4, 26.8.1). Only `ticcksel=4` converts, at
  2048/s (0x7800 = 15 s, 0xa000 = 20 s). Any other value: the rate is not known here (the 26.8
  line prints `-1 ms`), so use `suspended`. It is written before the CL0 re-arm and every
  syscore resume, so a resume that hangs later still has it. The same count is in the `rtc`
  crumb's `tick=+<hex>` and in the 26.8 line's `ticks +N (M ms)`, with the same TICCKSEL. All
  three start at the arming in `.prepare_late`, a few ms before the call. Without `tick`
  (`dat ... aprtc=skip`: AP RTC not armed, or the CAL exit failed) only `suspended` is left, and
  a dark try has no elapsed time at all.

A PASS is the r24 plan with try 1 sleeping to the alarm, in this order:
- `deep cycle: slept ... wake irq 84`, and the plan line's `suspended` near 15000 ms;
- the `back` crumb with `stat` bit 0;
- `pads` with ok=1, `cal exit=0` (any `retry=`), `dat left=0 aprtc=read`, `tick aprtc=+` about
  0x7800 (15 s) with `ticcksel=4`, `wdt deep_return=1` with `cnt` going down, and the CL0 note;
- `sys`, the `rtc` crumb with `INTP=0` and `tick=+` about 0x7800, `done`, and the 26.8 line
  `woken by EINT (bit 0 ...)`;
- every thaw line;
- Bluetooth working.

Which wake ended each deep try (26.8.4). WAKEUP_STAT bit 0 only says "an EINT that 0x60c leaves
enabled": the PMIC line (gpa0-1, the S2MPS18 IRQ, Linux IRQ 84) or the power key (gpa2-4). That it
was the PMIC RTC alarm needs all four of: the `back` crumb's `stat` (the earliest read after the
return), the `smc` crumb's `stat` at the entry (it must be 0/0, else the bit was set before the
sleep, 24-25), the elapsed time (the plan's `suspended` and the AP RTC ticks above, about the
alarm's 15 s; not `ret`'s `dt`), and `wake irq 84` in the plan line. Bit 1 says only that the AP
RTC alarm was pending when the APM serviced the wake. Three more inputs tell the cases apart:
- the PMIC RTC alarm after the resume (fix4, Sol R3-4): the line `crownlte trial: RTC alarm 0
  interrupt after PMIC wake arm #N` with N this suspend's arm number (`PMIC IRQ wake armed for
  this suspend #N`; `drivers/mfd/s2mps18-acpm.c:409`), or `irq_stats`' `alarms` counting up
  across the try, if the run reads `.../s2mps18-pmic/irq_stats` before and after (`:968`). The
  PMIC interrupt on gpa0-1 is level low (`:46`) and stays asserted until the S2MPS18 driver
  services it, so a PMIC alarm that fired during the sleep is still handled right after the
  resume, even if its EINT never woke the PMU. **Not IRQ 84**: the plan line's `wake irq 84` and
  IRQ 84 in `/proc/interrupts` are the parent line (gpa0-1), which counts every S2MPS18
  interrupt, not only the RTC alarm. The plan line's `fired 1` is not the alarm either: Linux's
  boottime alarm expires by itself once the resume passes the alarm time;
- the owner's report of which key they pressed, if any (Power is gpa2-4, an EINT on bit 0).

| Sleep length (plan `suspended`; AP RTC ticks with `ticcksel=4`: `tick` `aprtc=`, `rtc` `tick=`, 26.8 `ticks`) | WAKEUP_STAT (`back` `stat`; `smc` `stat` at the entry) | Reading |
|---|---|---|
| about 15 s | bit 0; 0/0 at the entry; `wake irq 84`; no key pressed | The PMIC RTC alarm woke it through gpa0-1. The AP RTC was taken back unfired (`INTP 0`) |
| not about 15 s | bit 0; 0/0 at the entry | Another EINT: the owner's key (gpa2-4) or another enabled pin. Read the wake IRQ, the owner's report and the 26.8 line; not the alarm |
| any | bit 0 already in `smc`'s `stat` | The bit was set before the sleep (24, 25): no evidence about the wake. Check the sleep length |
| about 20 s | bit 1 only, `INTP 0x2 (fired)` | **The AP RTC woke this attempt, and the resume works from that wake.** By itself it shows neither that the PMIC alarm fired nor that the EINT path is dead. Then: (a) the PMIC RTC alarm handled right after the resume (`RTC alarm 0 interrupt after PMIC wake arm #N` for this suspend, or `irq_stats` `alarms` up by one): the PMIC alarm fired and held its line, but bit 0 was not set, so the EINT wake did not reach the PMU. Look at gpa0-1 in SYS_SLEEP: the 0x60c bit, the alive filter, the pad. (b) Neither the line nor the counter: the PMIC alarm did not fire, or never reached its IRQ line (the PMIC side: the alarm setup, the S2MPS18 IRQ mask), so the EINT path was not tested. (c) Neither read (no trial line in the log, `irq_stats` not read): undecided between (a) and (b). IRQ 84's count does not decide it (the parent line) |
| about 20 s | bits 0 and 1 | Both were pending when the APM serviced the wake. Bit 0 may be the owner's Power key (gpa2-4), not the PMIC alarm: if the owner pressed a key, the try says nothing about the PMIC path. With no key, and the PMIC RTC alarm handled (the `RTC alarm 0 interrupt after PMIC wake arm #N` line or `irq_stats` `alarms`, not IRQ 84): the PMIC alarm came late, or the APM woke late; compare `back ... ms from the alarm` with 15 s and 20 s |
| dark, the owner's restart | the last crumb is `smc` | Neither input brought it back to C (the `smc` row above). The two s1c tries (26.8.1) read the same way |
| dark, the owner's restart | the last crumb is `ret`, `back`, `pads`, `cal`, `dat` or `tick` | It woke (`back` `stat` is the source) and the resume hangs before CL0 is re-armed (26.9.2); `cal` with `retry=N` is the DAT retry, `dat` with `aprtc=read` the AP RTC read (the first table) |
| dark, the owner's restart | the last crumb is `wdt` with `deep_return` -5 or -16, or `sys` or `rtc` after such a `wdt` (or with CL0 not armed) | It woke; the hang is after the CAL exit, with no proven watchdog, so a self-reset was not guaranteed (the first table) |
| a self-reset | the last crumb is `wdt` with `deep_return` 1 or 0, or `sys` or `rtc` after it; or after `-5` (the counter clock came back) or `-16` (the recovery's re-arm) | It woke; the hang is after the CL0 re-arm (the first table and the `deep_return` table) |

### 26.8 deepret-a add-on: the AP RTC as a second wake input (TRIAL ONLY)

r25 is attended, so one run has to say as much as it can. If try 1 goes dark again, the crumbs (26.5)
tell a stall before the SMC from one after it, but not a dead EINT/PMIC wake from a dead resume. A
second wake input that does not use gpa0 or the PMIC separates those two cases, as long as that
input itself works in SYS_SLEEP.

#### 26.8.1 The AP (SoC) RTC on 6.12

- **No driver binds it on either kernel.**
  - 6.12 has no node and `# CONFIG_RTC_DRV_S3C is not set` (r13-sol-out `.config`).
  - 4.9 has the node (`rtc@141E0000`, `samsung,exynos8-rtc`, SPI 31 alarm and 32 tick; K49 dts:9431-9435)
    but the same `# CONFIG_RTC_DRV_S3C is not set` (crownlte-hid `out/.config:4262`).
  - The system RTC on both is the S2MPS18 (`CONFIG_RTC_DRV_S2MPS18_ACPM=y`, rtc0, HCTOSYS). The sleep
    driver registers no RTC device and never writes the time, so it cannot conflict with rtc0.
- **Clocks.**
  - The exynos8 variant runs without clock control (`clock_ctrl_disable`, K49 `rtc-s3c.c:806`).
  - Its APB clock is CMU_APM's APBIF_RTC gate (0x14002020, automatic clock gating). Its Q-channel
    (0x14003028) is in 4.9's `save_sleep` list (`flexpmu_cal_system_exynos9810.h:1154`), so the CAL
    saves and restores it across SYS_SLEEP. S1a read 0x3f0002.
  - The counter runs on the PMIC's 32 kHz output: RTCBUF 0x45; 4.9 sets bit 2
    (`drivers/regulator/s2mps18.c:1269`).
  - No 4.9 source says whether that output keeps running in SYS_SLEEP. The tick count below measures
    it.
- **What this phone showed** (suspend-s1.md 2, 3.6-3.10; 2026-11-07 and 2026-11-14):
  - The block is readable and non-secure (no abort). BCDSEC counts.
  - RTCCON 0x140: RTCEN 0, TICEN 1, TICCKSEL 4, so CURTICCNT counts 2048/s. The calendar was never set
    (BCDYEAR 0xbbf).
  - SPI 31 is Group 1.
  - **S1b: 2 of 2 seconds alarms fired on time with RTCEN 0** (`rtcen-needed=0`), so arming needs no
    RTCCON write.
  - The registers survive a warm reset, not a PINRESET (3.8).
- **Against it:**
  - s1c-r4 and s1c-r7 slept with exactly this alarm (+12 s, 0x610 0xd00f7e7c) and stayed dark until
    the owner's forced restart (suspend-s1.md 3.7, 3.10).
  - Those runs had no crumbs, so like r24 they do not tell a dead wake from a dead resume.
  - 4.9 never wakes SYS_SLEEP through bit 1: its mode 8 mask 0xD00F7E7E masks it, and
    `exynos_rtc_wakeup()` returns -ENXIO for that configuration.
- **Verdict.** Usable as a TRIAL ONLY second input. Arming needs only the block's own INTP, ALMSEC and
  RTCALM, plus the existing 0x610 mask path. It is not proven to wake SYS_SLEEP; r25 is its test.

#### 26.8.2 What runs (`drivers/soc/samsung/exynos9810-sleep.c`)

- **Gate.**
  - `e9s_plan_deep_step()` (`:2465`): a running plan whose PMIC RTC alarm is started, on a deep step,
    either attempt.
  - The block is mapped only in `e9s_trial_aprtc_map()` (`:2674`). `e9s_trial_start()` calls it after
    its no-plan return and the PM notifier (`:2709`).
  - A daily DT has no plan, so the block is never mapped or read.
  - The address is fixed in the driver (`:178`), like SPI 422 in 25: no DT change.
- **`.prepare_late`** (`:1636`), after 25's 0x644 retry mask and before the wake status clear:
  `e9s_trial_aprtc_arm()` (`:1492`).
  - `s` = the time left to the PMIC alarm, rounded up, + 5 s: +20 s for a 15 s step, at most 55. A
    seconds-only match fires within (s-1, s] s, so at least 4 s after the PMIC alarm. That keeps the
    EINT/PMIC wake the first one tried.
  - Not armed, with one line, if: the block is not mapped; an earlier disarm failed; `s` > 55;
    RTCCON CLKRST is set; RTCALM is anything other than 0 or 0x41 (our own leftover); or BCDSEC is not
    BCD.
  - The ownership flag is set before the first write (for the panic notifier).
  - The writes: INTP bit 1 (write 1 to clear) if it is set; ALMSEC; RTCALM 0x41 (ALMEN | SECEN).
    Both are read back. On a mismatch: disarm, a MISMATCH line, and 0x610 is not touched.
    fix3 (26.10): first RTCALM 0 and the INTP clear, both read back, whatever the sample showed;
    only then ALMSEC and RTCALM 0x41.
  - Then 0x610, as 25 does 0x644: the value is saved, the DT value without bit 1 is written and read
    back, all in one line. The line says MISMATCH on a write error, or on a read back that differs
    outside bit 12 (which reads 0).
- **The CAL arming.** `e9s_write_sleep_masks(c->trial_m644, c->trial_m610)` clears bit 1 in its 0x610
  write (`:1153`), and the read-back check expects that (`:1264`). Syscore resume writes the DT values.
- **The take-back** (`e9s_trial_aprtc_back()`, `:1457`).
  - It reads INTP, BCDSEC and CURTICCNT, then calls `e9s_aprtc_off()` (`:1415`). That writes RTCALM 0
    and the INTP write-1-to-clear, and checks both.
  - If the check fails: no AP RTC alarm for the rest of the boot, the ownership is kept, and ALMSEC
    is set to 0x7f (never matched) if ALMEN stays on.
  - Where it runs:
    - In syscore resume, right after the CAL exit or earlywakeup, when the SMC was made (`:2296`). It
      writes the crumb `rtc INTP=<x> sec=<before>-><after> alm=<x> tick=+<x> off=<0|-5>` between `cal`
      and `done`. Nothing printed.
    - Otherwise at `.wake` (`:2017`, `e9s_trial_aprtc_wake()` `:1570`): a refusal, no SMC, or an abort
      before the CPU freeze.
  - **Never earlier in the resume.** The CAL exit restores CMU_APM; the APBIF_RTC Q-channel is in the
    SYS_SLEEP save list (26.8.1). 4.9's CAL exit ran first in its syscore resume (26.2 (c)). So the AP
    RTC is not touched before the point where 4.9 had its APM block back. Reading it right after the
    return could stall on an unrestored clock, and the `wdt` crumb would then misplace that stall in
    the syscore resumes before ours. `.enter` never touches the AP RTC; the test checks that.
    fix3 (26.10): the one exception is the `dat` crumb's CURTICCNT read at the end of the CAL exit
    helper, only while the APB flag is clear (a CAL exit or earlywakeup that returned 0, 26.9).
- **The `.wake` lines** (after 25's 0x644 restore, before any pads restart):
  - `deep cycle: AP RTC alarm (+20 s, ALMSEC 0x..) taken back after the CAL exit|at .wake: INTP <x>
    (fired|not fired), BCDSEC a -> b, ticks +N (M ms), WAKEUP_STAT <x>: woken by EINT (bit 0 ...) |
    the AP RTC alarm (bit 1): no EINT/PMIC wake | both | neither | no sleep; disarm read back clear |
    NOT verified ... MISMATCH`;
  - then `0x610 back to the saved <x>, write <r>, read back <x>`.
- **Panic.** `e9s_aprtc_panic()` (`:1438`) disarms while the alarm is owned.
- **Not covered.**
  - A CL0 reset, or a restart without a panic, between the arming and the take-back leaves the alarm
    armed until a PINRESET.
  - That window is the entry (milliseconds) and the resume up to the CAL exit. A hang there ends in
    the re-armed CL0's reset, and the alarm is left armed.
  - It then matches once a minute until a PINRESET (the owner's Power + Vol Down clears it, 3.8).
    4.9 masks bit 1 in SYS_SLEEP, so Lineage's sleep does not see it; SPI 31 has no 4.9 handler. The
    next trial boot arms over a 0x41 leftover (fix3: after turning it off and clearing INTP, 26.10).
  - fix2 (26.9.3): CL0 is now re-armed after the CAL exit, so a hang from the return to the CAL
    exit stays dark; and while the APB clock is not known to be on (a panic there, or a failed CAL
    exit) nothing touches the AP RTC, so the alarm stays armed in the same way.
- **Writes, all TRIAL ONLY:** AP RTC INTP, ALMSEC and RTCALM; PMU 0x610.
  - Never RTCCON, the time or the tick unit.
  - Never the GIC: SPI 31 stays disabled, and the PMU wake does not use the GIC (suspend-s1.md 3.1).
  - No PMIC, charger, firmware or NVM write.

#### 26.8.3 Tests and build

- **`e9810-sleep-test.sh`**: 849 checks.
  - The undo test runs the real functions against an AP RTC model: 33 new scenarios.
    - No plan, an s2idle step, s2idle, not mapped.
    - A sleep woken by EINT, by the AP RTC, by both, by neither.
    - An early return; refused in `.enter`; no SMC; aborted.
    - Each refusal: RTCALM in use, CLKRST, BCD invalid (0x5a, 0x4a, 0x60), too far out.
    - The edges: +55, already due, a whole second, the minute wrap.
    - A leftover 0x41 with a stale INTP; an ALMSEC write that does not stick.
    - A disarm that does not stick (ALMEN and INTP), with the panic retry and no later arming.
    - The panic notifier, owned and not owned.
    - 0x610: a failed write, a failed write that still reads back, a stuck bit, the boot value 0.
    - A TICCKSEL other than 4, and together with 25's 0x644 mask.
  - New structure checks:
    - The base address; one mapping site, after the no-plan return and the PM notifier.
    - Only INTP, RTCALM and ALMSEC are written.
    - The gate.
    - The order in `.prepare_late`, syscore resume (after the CAL exit) and `.wake`; `.enter` never
      touches the AP RTC, and the mock fails any AP RTC access after the SMC before the CAL exit.
    - The 0x610 clear in `e9s_write_sleep_masks()` (the undo test mocks it).
    - The panic notifier registered only beside the mapping.
    - No printk in the interrupts-off helpers.
- **`sleepu-plan-test.py`**: PASS, with 3 new checks (mapped once with a plan; never without a plan or
  without the PM notifier). Mutants: 33 of 33 (3 new).
- **`e9810-sleep-watch-test.sh`**: 482995 checks, unchanged, passing.
- **Mutants** (`/mnt/ssd/deepret-a-fix3/rtc2-mutants.py` on gekko, moved there in 26.10, outside the
  tree): 48 of 49 killed.
  - The survivor drops the bit 12 mask from the 0x610 restore's comparison. It is equivalent: the
    saved value is itself a read back of 0x610, so bit 12 reads 0 in both.
- W=1 clean: `exynos9810-sleep.o`.
- **Image** from deepret-a (`make O=/mnt/ssd/r13-sol-out ARCH=arm64 LLVM=-18 -j2 Image`, config
  31502178 unchanged):
  - Image `5a280a2d1910f2bcd464211a9394efc3f039324cfb00408c545eae8f6939a867` (33808392 bytes);
  - vmlinux `d082aac4ac9912aa7cc89deccf7aa38737c8349223ddcd9eee6916b37671cb57`;
  - System.map `033a4dae073c88680401b95ad2996928d3a4eaeb9b7b75974006b9899810ec16`.
- This supersedes 26.6's Image. The sleepu DTB stays 83a66b3d. Build only, not run.

#### 26.8.4 Reading r25

The table at the end of 26.7 gives the readings (fix3, Sol R2-4, rewrote the first two):
- about 15 s with bit 0, `wake irq 84` and no key pressed: the PMIC wake works;
- about 20 s with bit 1 only and `INTP 0x2 (fired)`: the AP RTC woke this attempt and the resume
  works. Whether the PMIC alarm fired, and so whether the EINT path is dead, needs the S2MPS18
  RTC alarm after the resume: the `RTC alarm 0 interrupt after PMIC wake arm #N` line or
  `irq_stats` `alarms`, not IRQ 84, the parent line (fix4; 26.7, the bit 1 row: cases (a), (b),
  (c));
- bits 0 and 1: bit 0 may be the owner's Power key; it is the PMIC only with no key pressed and
  the PMIC RTC alarm handled (that line or counter);
- dark with `smc` last: neither input brought it back, or the resume dies before C.

Notes on the numbers:
- **The sleep length.** Take it from the plan line's `suspended` (timekeeping's sleep time from the
  S2MPS18 RTC) and from the AP RTC ticks at 2048/s when `ticcksel=4`: the `tick` crumb's
  `aprtc=+` (fix4; fix3 had it in `dat`), the `rtc` crumb's `tick=+` and the 26.8 line's `ticks`.
  The `ret` crumb's `dt` counts CNTPCT, which the
  trial DT declares stopped in suspend (`arm,no-tick-in-suspend`): it is not the sleep.
- **A late AP RTC wake.** With bit 1 only, the plan verdict usually reads `wake-irq-not-s2mps18`
  (INCONCLUSIVE) and the step ends: the AP RTC has no Linux IRQ. The 26.8 line is the evidence. If
  the PMIC alarm fired too (case (a)), IRQ 84 can still be handled during the resume and show up
  as the wake IRQ; then the sleep length and the 26.8 line's bit 1 decide.
- **A dark try** says nothing new about the AP RTC: s1c-r4 and s1c-r7 were dark with it too. What is
  new is the `smc` or `back` crumb.

### 26.9 fix2 (Sol R1 on c829f95eb: CHANGES, 2026-11-27)

Sol R1 found five problems (26.9.3). The lead added one decision: run the resume in 4.9's order.
Code: dc6cf22bf (`drivers/soc/samsung/exynos9810-sleep.c`, `drivers/watchdog/s3c2410_wdt.c`,
`include/soc/samsung/crownlte-wdt.h`, tests). Line numbers below are dc6cf22bf's.

#### 26.9.1 The resume order (lead decision)

**Chosen: the CAL exit in `.enter`, right after `cpu_suspend()` returns.** `.enter` calls
`e9s_deep_exit()` (`:1748`, called at `:1999`): the wake status read, the pad restore, the CAL
exit or earlywakeup, and the outputs' DAT retry. Then it re-arms CL0 (`:2009`). Syscore resume keeps
the rest: the AP RTC take-back, the masks, the CPU0 disarm, the routing, the ping and the wakeup
report.

Why not the syscore registration order:
- 6.12 runs syscore resumes in list order (`drivers/base/syscore.c:102`), which is registration
  order:
  - printk (early_initcall, `kernel/printk/printk.c:3791`);
  - cpu_pm (core_initcall, `kernel/cpu_pm.c:204`);
  - timekeeping, sched_clock and irq_pm (device_initcall: `kernel/time/timekeeping.c:1959`,
    `kernel/time/sched_clock.c:311`, `kernel/irq/pm.c:248`);
  - then the drivers at probe: pinctrl's EINT wake (`pinctrl-exynos.c:1140`), this driver
    (`exynos9810-sleep.c:3078`), cpuidle-exynos9810 (`cpuidle-exynos9810.c:1211`).
- A platform driver registers at probe. To get ahead of timekeeping it would need its own syscore
  ops from an initcall, and it still could not get ahead of cpu_pm. It would also move our syscore
  suspend, which runs the list backwards.
- `.enter` needs neither. The order no longer depends on probe or initcall order, and the suspend
  side does not change.
- The pad restore can move with the CAL exit. It ran in the same context (CPU0 alone, interrupts
  off). It uses only `clk_enable()` and register writes, and the CAL exit polls with `udelay()`
  (`pmucal_rae.c:84-101`). Neither uses timekeeping, which is still suspended in `.enter`. Our code
  around them writes only notes and crumbs; the CAL prints only on its own error paths, as it did
  in syscore resume.

**4.9** (K49): `exynos_pm_syscore_ops` is registered at arch_initcall (`exynos-pm.c:626`, `:640`).
Its resume (`exynos-pm.c:318-330`) runs `exynos_wakeup_sys_powerdown()`, which is
`cal_pm_exit()` or `cal_pm_earlywakeup()` (`exynos-powermode.c:673-688`). Before it come cpu_pm
(core_initcall, K49 `kernel/cpu_pm.c:256`) and pinctrl's pad restore (postcore_initcall, K49
`pinctrl-samsung.c:1335-1386`, `:1697-1701`). After it come timekeeping (K49
`timekeeping.c:1815`) and the CL0 watchdog's syscore resume (registered at probe, K49
`s3c2410_wdt.c:1291`; the resume is `:1051-1085`).

| After the firmware return | 4.9 (K49) | 6.12 deepret-a c829f95eb (old) | 6.12 fix2 (new) |
|---|---|---|---|
| 1 | cpu_pm resume (CPU and GIC CPU interface system registers) | `back` crumb: 4 PMU reads, on daily DTs too | `ret` crumb: RAM only |
| 2 | pinctrl pad restore: ALIVE, FSYS0/1, PERIC0/1 | **CL0 re-arm: WTCON/WTDAT read and written before the CMU_PERIS restore** | `back` crumb: 4 PMU reads, trial only |
| 3 | **CAL exit or earlywakeup**, then the wakeup reason | cpu_pm resume | wake status: PMU, ALIVE EINT_PEND |
| 4 | timekeeping, sched_clock | timekeeping (the MCT broadcast's `tick_resume`), sched_clock, irq_pm | pad restore |
| 5 | **CL0 watchdog: routing, WTDAT, WTCNT, WTCON** | pinctrl's EINT wake (0x60c back) | **CAL exit or earlywakeup**, DAT retry |
| 6 | the device resume | ours: wake status, pad restore, **CAL exit**, AP RTC take-back, masks, CPU0 disarm, routing, ping | **CL0 re-arm, proven** (26.9.3 item 4) |
| 7 | | cpuidle-exynos9810 | cpu_pm, timekeeping (MCT), sched_clock, irq_pm, pinctrl's EINT wake |
| 8 | | | ours: AP RTC take-back, masks, CPU0 disarm, routing, ping, report; then cpuidle-exynos9810 |

There are two differences from 4.9 left, both deliberate:
- cpu_pm now resumes after the CAL exit; 4.9 resumed it before. The CAL exit writes the PMU, the
  CMUs and the pad retention. cpu_pm writes CPU system registers and the GIC, whose Q-channel
  (QCH_CON_GIC, `flexpmu_cal_system_exynos9810.h:300`) the CAL restores. Neither depends on the
  other, and the GIC now comes after its restore.
- The wake status is read before the CAL exit, as since 24; 4.9 read it after.

#### 26.9.2 What runs before the CAL exit now

The CAL restores the `save_sleep` list (`flexpmu_cal_system_exynos9810.h:131`) after its exit
sequence (`pmucal_system.c:159`, then the restore at `:167`). Nothing that runs before it reaches a
block of that list, except blocks the CAL exit itself or 4.9 reached at the same point:
- **arm64 `cpu_suspend()`'s return** (`arch/arm64/kernel/suspend.c:97`): system registers only.
- **The `ret` crumb**: the cycle's fields, CNTPCT (a system register), and the pstore console
  record in DRAM.
- **The `back` crumb** (trial only) **and the wake status read**: the PMU (0x14060000) and the
  ALIVE GPIO block's EINT_PEND. Their Q-channels are in the list (APBIF_PMU_ALIVE, APBIF_GPIO_ALIVE:
  `:1155`, `:1156`). The CAL exit sequence itself writes the PMU and INTR_GEN before its restore
  (`exit_sleep`, `:1237-1240`), and 4.9's pinctrl syscore resume used the ALIVE bank before its CAL
  exit.
- **The pad restore**: the FSYS0, FSYS1, PERIC0 and PERIC1 GPIO controllers (QCH_CON_GPIO_*,
  `:759`, `:721`, `:393`, `:345`). It must come before the retention release (section 20), and
  4.9 did the same.
- **No longer before it:** CL0 (QCH_CON_WDT_CLUSTER0, `:293`), the MCT (QCH_CON_MCT, `:298`), the
  GIC (`:300`) and the AP RTC (APBIF_RTC, `:1154`).

**The cost.** CL0 is re-armed only after the CAL exit, as on 4.9. A hang between the return and the
CAL exit is therefore not reset: the phone stays dark with `ret`, `back` or `pads` as the last
crumb. The old order covered that stretch, but it did so by touching CL0 before its Q-channel was
restored (item 1).

#### 26.9.3 Sol R1 items

1. **HIGH, CL0 read before the CAL restores its PERIS mux and Q-channel**
   (`s3c2410_wdt.c:1723` on c829f95eb). Closed by 26.9.1: in `.enter`, `e9s_deep_exit()` runs at
   `:1999` and the re-arm at `:2009`. The test mocks assert the order (the CAL exit or earlywakeup
   comes first, and neither runs inside syscore resume).
2. **HIGH, the `back` crumb's PMU reads before the trial gate** (`:1832` on c829f95eb). The first
   write after the return is now the `ret` crumb (`:1971`): ret, the PSCI result, smc and `dt`,
   with no MMIO. The `back` crumb's four PMU reads run only under `if (e9s_plan_running())`
   (`:1973`). A daily DT reads nothing there; the undo test counts the 0x880 reads.
3. **HIGH FAULT, AP RTC MMIO before its APB clock is back** (`:1441`, `:2295` on c829f95eb).
   - The new flag `e9s.aprtc_apb_off` means the APB clock is not known to be on.
     - It is set right before the `smc` crumb and the call (`:1956`).
     - It is cleared by a CAL exit or earlywakeup that returned 0 (`:1804`), and when no call was
       made (`:1979`).
   - While the flag is set, nothing touches the AP RTC:
     - the take-back (`:1479`) records `off=-11` (-EAGAIN), and the `rtc` crumb shows it;
     - the panic notifier (`:1457`) skips it;
     - the arming (`:1535`) refuses, with `its APB clock is not known to be on: a CAL exit
       failed`;
     - `.wake` (`:1608`) prints `AP RTC alarm (+20 s, ...) NOT taken back: its APB clock is not
       known to be on (CAL exit <ret>), so it stays armed ... MISMATCH`.
   - A failed CAL exit leaves the flag set for the boot, so the alarm stays armed and owned. 0x610
     goes back to the DT value in syscore resume and to the saved value at `.wake`, as before; that
     is the PMU, not the AP RTC.
   - **What clears an alarm left armed (also after a warm boot):**
     - Nothing wakes from it. 4.9's mode-8 mask and the daily DTs' 0x610 (0xD00F7E7E) mask bit 1 in
       SYS_SLEEP. SPI 31 has no handler on either kernel, so INTP only sets once a minute.
     - The next trial boot's arming accepts the 0x41 leftover and rewrites ALMSEC and INTP
       (fix3, 26.10: RTCALM 0 and INTP cleared and read back first).
     - A PINRESET (Power + Vol Down) clears the block (suspend-s1.md 3.8).
4. **MED, `deep_return=0` checked only WTCON and WTDAT** (`s3c2410_wdt.c:1731` on c829f95eb).
   - `s3c2410wdt_crownlte_deep_return()` (`s3c2410_wdt.c:1724`) now calls
     `s3c2410wdt_crownlte_prove()` (`:1750`), the proof the sleep watch's recovery uses, before
     it may keep the counter:
     - the PMU routing the CL0 backstop relies on: 0x408 AUTOMATIC_WDT_RESET_DISABLE and 0x40c
       MASK_WDT_RESET_REQUEST, bit 24 clear in both;
     - WTCON enable and reset;
     - WTCNT read twice and going down. The second read is polled until WTCNT changes, at most
       50 ms; one tick is under 2 ms for the counts this driver loads.
   - Anything else is re-armed (routing, WTDAT, WTCNT, WTCON) and proven again (`:1763`). It
     returns 1 if that proof holds and -EIO if not (`:1765`). A cleared counter enable shows up as
     WTCNT not counting.
   - The `wdt` crumb (`exynos9810-sleep.c:2011`) carries what was read: the WTCON found, the
     WTCON after, WTCNT twice with the wait, and both PMU words.
   - The note at the first CPU_ON (`:2372`) is an info line for 1, and an error line for -EIO and
     -EBUSY.
   - Daily cost: one WTCNT tick of polling per deep cycle with CL0 kept armed, at most 50 ms if the
     counter does not run.
5. **MED, the r25 reading tables overstated** (`sleep-1.md:4117`, `:4137` on c829f95eb).
   Rewritten in 26.7 for the new crumbs:
   - `smc` is written before `cpu_suspend()`, so it does not prove the SMC was made;
   - a last `ret` or `back` now points at the wake status read or the pad restore, not at a CL0
     helper;
   - bit 0 means an EINT. That it was the PMIC RTC needs the earliest wake snapshot (`back`
     `stat`), the entry status (`smc` `stat` 0/0), the elapsed time (`dt`, `suspended`) and IRQ 84.

#### 26.9.4 Crumbs after fix2

Every deep cycle of a trial plan writes at most 10 crumbs (r24 Image: 9).

| Step | Where (dc6cf22bf) | Fields |
|---|---|---|
| `enter` | start of `.enter` (`:1850`) | - |
| `smc` | the last code before the CNTPCT read and `cpu_suspend()` (`:1958`) | 0x60c, 0x610, WAKEUP_STAT/2 at the entry, INFORM0, CL0 timeout |
| `ret` | the first code after the return (`:1971`) | ret, the PSCI ret, smc, `dt` (CNTPCT ticks across the call); RAM only |
| `back` | next, trial only (`:1974`) | WAKEUP_STAT/2 raw (the earliest read), INFORM, FLEXPMU_INFORM 0x880 |
| `pads` | after the pad restore, before the CAL call (`:1795`) | banks restored and saved, ok |
| `cal` | after `cal_pm_exit()` or `cal_pm_earlywakeup()` (`:1800`) | which one, ret |
| `wdt` | after the CL0 re-arm, only when CL0 is armed (`:2011`) | `deep_return`, WTCON found, WTCON after, WTCNT twice and the wait, PMU 0x408/0x40c |
| `sys` | start of our syscore resume, after the other syscore resumes (`:2371`) | - |
| `rtc` | after the AP RTC take-back, when one was armed (`:2395`) | INTP, BCDSEC before and after, ALMSEC, ticks, `off` (0, -5, or -11 not touched) |
| `done` | end of syscore resume (`:2410`) | the CPU0 disarm result |

An early return writes the same crumbs with `dt` near 0 and `cal earlywakeup=0`. 26.7 has the
reading.

#### 26.9.5 Tests and build

- **`e9810-sleep-test.sh`**: 849 checks.
  - New structure checks:
    - in `.enter`, the order is `smc`, CNTPCT, `cpu_suspend()`, CNTPCT, `ret` (no register read
      between the call and the gate), the gate, `back`, the no-SMC branch, `e9s_deep_exit()`, the
      re-arm, `wdt`;
    - `ret` reads no register;
    - the three APB flag sites, and the flag checked before any AP RTC access in the take-back,
      the panic notifier and the arming;
    - nothing of the CAL exit, the pads, the wake status or CL0 is left in syscore resume;
    - `e9s_deep_exit()` keeps the wake status, pads, CAL, DAT retry order, writes no PMU register,
      and prints nothing;
    - the watchdog's proof comes before "kept", and again after the re-arm.
  - Undo test scenarios: 71 undo, 21 thaw-log, 11 wake status clear, 7 window, 9 trial mask, 12
    crumb (2 new) and 36 AP RTC (3 new).
    - The mocks assert that the pad restore and the CAL exit or earlywakeup run outside syscore
      resume and that CL0 comes after the CAL exit. They also assert that the AP RTC is never
      touched while the flag is set.
    - The new scenarios: CL0 -EIO, as an error note; a failed CAL exit, with CL0 still re-armed;
      a panic at the CAL exit's start; a failed CAL exit and a failed earlywakeup with the AP RTC
      armed. The daily (no plan) scenario now also checks that 0x880 is never read.
- **`crownlte-wdt-rearm-test.py`**: 200482 checks.
  - New scenarios: the proof that keeps a counter; WTCON and WTDAT kept but the routing masked
    (re-armed, 1); the counter clock gated (-EIO, NOT_COUNTING); the proof cleared on -EPERM and
    -ENODEV.
  - Mutants: 59 of 59 (4 new, 3 updated).
- **Mutants** of the sleep driver (`/mnt/ssd/deepret-a-fix3/fix2-mutants.py` on gekko, moved there
  in 26.10, outside the tree): 25 of 25 killed.
  - The order: the CAL exit back in syscore resume; CL0 before it; the CAL exit only after a real
    sleep; the pads or the wake status after the CAL; a CAL exit without the SMC.
  - The gate: `back` ungated; a PMU read in `ret`; no `ret`; `back` before `ret`.
  - The APB flag: never set; cleared on a CAL error; ignored by the take-back, the panic notifier
    or the arming; left set without a call; a skipped take-back reported as a normal one, or left
    armed.
  - CL0: the -EIO note missing or at info level; no `wdt` crumb; the re-arm only after a real
    sleep.
  - rtc2's M27, M32 and M33, rewritten because their patterns no longer match.
  - rtc2's own set on this code: 45 of 49 killed. Three patterns no longer match (rewritten above)
    and one is the known equivalent (26.8.3).
- **Unchanged and passing:** sleep watch 482995, sleepu plan 198 (mutants 33 of 33), pad restore 39,
  EINT 102, BT sleep 9, UART resume 9, UART ops 17, UART startup 9, loglimit.
- **W=1 clean:** `exynos9810-sleep.o` and `s3c2410_wdt.o`, and every configured object that includes
  `crownlte-wdt.h`: `cpuidle-exynos9810.o`, `exynos9810-sleep-watch.o`, `exynos9810-pm.o`,
  `exynos9810-abox-a2.o`, `exynos9810-audio-a3.o`.
- **Image** from dc6cf22bf (`make O=/mnt/ssd/r13-sol-out ARCH=arm64 LLVM=-18 -j2 Image`, config
  31502178 unchanged):
  - Image `010397db5b1b9b0a17b819129cda20d6fcde2dcba3d11f393302a6ce9d2adb7d` (33808392 bytes);
  - vmlinux `3b1bff210e78b318b12794285a2deaee3d6c7f621c274efde4f149aec5426d30`;
  - System.map `3d4ec2c99ce03df89f57d1cfb8948dacab0a2ecadfaaedacd175cf28f9e463fb`.
- This supersedes 26.8.3's Image. The sleepu DTB stays 83a66b3d. Build only, not run.

### 26.10 fix3 (Sol R2 on bf13fb7c4: CHANGES, 2026-11-27)

Sol R2 found one code fault and three overstated readings. Code: b5fcc1339
(`drivers/soc/samsung/exynos9810-sleep.c` and its tests). Line numbers below are b5fcc1339's.

#### 26.10.1 Sol R2 items

1. **MED FAULT, a leftover alarm can leave a stale pending bit** (`:1541-1564` on bf13fb7c4).
   - The arming sampled RTCALM and INTP, accepted a 0x41 leftover, and cleared INTP only if the
     sample showed it set. The leftover's comparator stayed on through that, so a match after the
     sample left INTP set. The new alarm then read as fired.
   - Now (`e9s_trial_aprtc_arm()`, `:1521`): after the checks, owned (`:1558`), then
     `e9s_aprtc_off()` (`:1567`, the function at `:1428`): RTCALM 0 first, then the INTP
     write-1-to-clear, both read back. This runs every time, whatever the sample showed.
   - If they read back clear: owned again (`:1573`), then ALMSEC and RTCALM 0x41 as before.
   - If not: not armed and 0x610 not touched, with one line:
     `deep cycle: AP RTC alarm NOT armed: RTCALM 0 and the INTP clear before the arming did not read
     back (RTCALM <x> INTP <x>, were <x> <x>): no AP RTC alarm for the rest of this boot, the PMIC
     RTC (EINT) is the only timed wake MISMATCH`.
     The off helper's own failure path applies: `aprtc_stuck` (no later arming this boot), the
     ownership kept (the panic notifier tries again), and ALMSEC 0x7f if ALMEN stays on.
   - Cost: two writes and two reads per trial deep cycle. Daily DTs never map the block.
2. **MED, `ret` `dt` is not the elapsed sleep** (`sleep-1.md:4130`, `:4151`, `:4161` on
   bf13fb7c4).
   - The trial DT has `arm,no-tick-in-suspend` (`exynos9810-crownlte-sleep1.dtsi:128`), so CNTPCT
     is not assumed to count in SYS_SLEEP. 26.7 now takes the sleep from the plan line's
     `suspended` (boottime minus monotonic: timekeeping's sleep time from the S2MPS18 RTC) and
     from the AP RTC ticks. The PASS is about 15 s on those, not on `dt`.
   - The `back` crumb cannot carry the AP RTC ticks: it runs before the CAL exit, while the APB
     flag is set (26.9). The new `dat` crumb (item 3) can, so it does:
     `aprtc=+<ticks since the arming>` (2048/s). It is one CURTICCNT read (`:1851`), only with
     the alarm armed and the flag clear, that is, after a CAL exit or earlywakeup that returned 0.
     It is written before the CL0 re-arm and every syscore resume.
   - The `rtc` crumb (`:2427`, `tick=+`) and the 26.8 line (`ticks`) keep the same count. Those
     two come later.
3. **MED FAULT, the last-crumb table** (`sleep-1.md:4133-4136` on bf13fb7c4).
   - A last `cal` meant either the outputs' DAT retry (`:1835`) or the CL0 re-arm.
     - `cal` now carries `retry=<banks>` (`:1817`): the banks the retry rewrites next, 0 when no
       retry runs (no mismatch, or an incomplete restore, which restarts at `.wake`).
     - The new `dat` crumb ends `e9s_deep_exit()` (`:1851`, `:1854`): `left=<banks still wrong>`,
       plus `aprtc=` (item 2).
     - So a last `cal` with `retry=N` is the DAT retry. A last `cal` with `retry=0` leaves only
       `dat`'s AP RTC read. A last `dat` is the CL0 re-arm (with CL0 armed) or the syscore
       resumes before ours (without).
   - A last `wdt` with `deep_return` -5 or -16 means no proven watchdog. No self-reset is
     predicted, and the same holds for a later `sys` or `rtc`. 26.7's tables say so: the
     `deep_return` table and two "dark" rows, one with and one without a self-reset.
4. **MED FAULT, the bit 1 and bits 0+1 readings** (`sleep-1.md:4169-4170`, `:4319-4321` on
   bf13fb7c4).
   - Bit 1 alone shows that the AP RTC woke this attempt and that the resume works from that
     wake. It does not show that the PMIC alarm fired, or that the EINT path is dead.
   - The bit 1 row now splits on IRQ 84 and the S2MPS18 RTC alarm after the resume. The PMIC
     interrupt is level low (`drivers/mfd/s2mps18-acpm.c:46`), so an alarm that fired is still
     handled right after the resume:
     - handled: the PMIC fired and bit 0 never came, so the EINT wake failed;
     - not handled: the PMIC alarm did not fire, and the EINT path was not tested;
     - not read: undecided.
   - With bits 0 and 1, bit 0 may be the owner's Power key (gpa2-4). The row now asks for the
     owner's report and IRQ 84. The plan line's `fired 1` is not the PMIC alarm's state: Linux's
     boottime alarm expires by itself once the resume passes the alarm time.
   - 26.8.4's summary follows the table.

#### 26.10.2 Crumbs after fix3

Every deep cycle of a trial plan writes at most 11 crumbs: 26.9.4's ten plus `dat`.

| Step | Where (b5fcc1339) | Fields |
|---|---|---|
| `enter` | `:1882` | - |
| `smc` | `:1990` | as 26.9.4 |
| `ret` | `:2003` | as 26.9.4; `dt` is CNTPCT, not the sleep |
| `back` | `:2006`, trial only | as 26.9.4 |
| `pads` | `:1811` | as 26.9.4 |
| `cal` | `:1817` | `exit=` or `earlywakeup=` the ret, **`retry=`** the banks the DAT retry rewrites next |
| **`dat`** | `:1851`/`:1854`, the end of `e9s_deep_exit()` | `left=` the banks still wrong after the retry; `aprtc=+` the AP RTC ticks since the arming, when armed and its APB clock is back |
| `wdt` | `:2043`, CL0 armed only | as 26.9.4 |
| `sys` | `:2403` | - |
| `rtc` | `:2427`, AP RTC armed only | as 26.9.4 |
| `done` | `:2442` | as 26.9.4 |

#### 26.10.3 Tests and build

- **`e9810-sleep-test.sh`**: 849 checks.
  - Undo test scenarios: 71 undo, 21 thaw-log, 11 wake status clear, 7 window, 9 trial mask,
    15 crumb (3 new) and 39 AP RTC (3 new). Every crumb order now has `dat` after `cal`.
  - The AP RTC model gained a comparator. An enabled alarm matches once, at the Nth AP RTC
    access after the first INTP read, while ALMSEC still holds the leftover's value.
  - New AP RTC scenarios:
    - a 0x41 leftover that matches at each of the 10 accesses after the sample. The alarm ends
      armed with INTP clear in every case, and the take-back reads `INTP 0 (not fired)`. Only
      the matches at the first two accesses happen; the comparator is off from the third;
    - a stale INTP that does not clear: not armed, one line, 0x610 untouched, still owned. The
      panic notifier retries, and the next cycle refuses with `an earlier disarm did not read
      back`;
    - a leftover whose RTCALM does not go to 0: not armed, ALMSEC 0x7f.
    - From a clean block, the arming now writes RTCALM 0, INTP, ALMSEC and RTCALM 0x41.
  - New crumb scenarios:
    - a DAT retry: `cal exit=0 retry=2`, the retry runs with six crumbs written (`cal` last),
      then `dat left=1`, and CL0 is re-armed with seven written;
    - a retry that takes every bank: `left=0`;
    - an incomplete restore: no retry, `retry=0`.
  - `dat`'s `aprtc=+7800` (15 s) and `+a000` (20 s), and `+0` on an early return. With a failed
    CAL exit, `dat` has no `aprtc=` and the AP RTC is not touched.
  - New structure checks:
    - in the arming: owned, `if (e9s_aprtc_off())` with its return, owned again, then ALMSEC
      and RTCALM 0x41, with no other INTP or RTCALM write and no AP RTC access in between;
    - `.enter` never touches the AP RTC;
    - `e9s_deep_exit()` has exactly one AP RTC access, the CURTICCNT read under
      `c->aprtc_armed && !READ_ONCE(e9s.aprtc_apb_off)`. It comes after the flag clear and the
      DAT retry, in the `dat` crumb, which is the helper's last statement;
    - the `cal` crumb's retry count.
- **Mutants** (`/mnt/ssd/deepret-a-fix3/fix3-mutants.py` on gekko, outside the tree): 17 of 17
  killed by the suite. All 17 are also killed by the undo test alone, without the structure
  checks.
  - The arming (5): no disarm; the old clear from the sample; a failed disarm still arms; the
    result ignored; not owned again.
  - The off helper (3): INTP cleared before RTCALM 0; INTP or RTCALM not read back.
  - The failure line without MISMATCH (1).
  - The crumbs (8): no `dat`; `dat` before the retry; `cal` without the count; the count with
    the pads not restored; `left` from before the retry; the AP RTC read with the flag set; the
    ticks not since the arming; CL0 before the end of the CAL exit.
  - fix2's set (`/mnt/ssd/deepret-a-fix3/fix2-mutants.py`): 25 of 25. Two patterns are anchored
    on the new `cal` comment (`fix2-mutants-fix3.py`, 2 of 2); the other 23 are unchanged.
- **Unchanged and passing:**
  - wdt model (`crownlte-wdt-rearm-test.py`), sleepu plan, sleep watch;
  - pad restore 39, EINT 102;
  - BT sleep 9, UART resume 9, UART ops 17, UART startup 9;
  - loglimit.
- **W=1 clean:** `exynos9810-sleep.o`.
- **Image** from b5fcc1339 (`make O=/mnt/ssd/r13-sol-out ARCH=arm64 LLVM=-18 -j2 Image`, config
  31502178 unchanged):
  - Image `419eadb539528ae08f005463f47afb65df53b26ef748a285bedfabe7c4bd961f` (33808392 bytes);
  - vmlinux `f064b8c3c3a1f64657d94abf50a921caed615ec53f210d274835c0202f937cf4`;
  - System.map `61f90e8add927f880e4e6fa76d6553a118efd0f32b880a2f00e5096069124d07`.
- This supersedes 26.9.5's Image. The sleepu DTB stays 83a66b3d. Build only, not run.
- The rtc2 and fix2 mutant scripts moved from `/mnt/ssd/` to `/mnt/ssd/deepret-a-fix3/`.

### 26.11 fix4 (Sol R3 on b38c77111: four reading items, 2026-11-27)

Code: 27a57c740 (`drivers/soc/samsung/exynos9810-sleep.c` and its tests). Line numbers below
are 27a57c740's; the table rows are in 26.7.

1. **A last `cal retry=N` could also be the AP RTC read** (`sleep-1.md:4135`,
   `exynos9810-sleep.c:1835`, `:1851` on b38c77111). fix3's `dat` did the CURTICCNT read inside
   its own crumb, after the retry. Now `dat` comes right after the retry, without the tick value,
   and says whether the read follows: `left=<n> aprtc=read` or `aprtc=skip` (`:1855`). The read
   then goes into a new `tick` crumb (`:1857`). So a last `cal` with `retry=N` is the retry; a
   last `dat aprtc=read` is the AP RTC read; a last `dat aprtc=skip` or `tick` is the CL0 re-arm
   (with CL0 armed) or the syscore resumes before ours (without). 26.7's first table has one row
   per case.
2. **`wdt` -5/-16 do not mean dark** (`sleep-1.md:4137`). `crownlte-wdt-rearm-test.py:829` and
   `:860` show a reset can still come: -5 (`-EIO`) keeps the re-arm, so it resets at the count if
   the counter clock returns; -16 (`-EBUSY`) after the sleep watch's recovery re-armed CL0 keeps
   that re-arm. The `deep_return` table, the `wdt`/`sys`/`rtc` rows and the dark rows at the end
   of 26.7 now say "a self-reset is not guaranteed", with those cases. Dark stays only for no
   `wdt` (CL0 not armed), a -5 with the reset disabled or masked in `pmu`, and -16 with no reload
   allowed.
3. **The ticks were read as 2048/s whatever TICCKSEL was** (`sleep-1.md:4155`,
   `exynos9810-sleep.c:1630`, `:1851`). `tick` carries `aprtc=+<hex> ticcksel=<n>`, with `n`
   RTCCON's TICCKSEL at the arming (`:1859`). 26.7 converts only `ticcksel=4` (2048/s; the trial
   read RTCCON 0x140). Any other value: use `suspended`. The `rtc` crumb's `tick=` and the 26.8
   line use the same RTCCON (the line already prints `-1 ms` off 4).
4. **The PMIC alarm is not IRQ 84** (`sleep-1.md:4185`). IRQ 84 (`wake irq 84`,
   `/proc/interrupts`) is the gpa0-1 parent line and counts every S2MPS18 interrupt. The bit 1
   and bits 0+1 rows, the inputs list above them and 26.8.4 now take the PMIC RTC alarm from the
   line `crownlte trial: RTC alarm 0 interrupt after PMIC wake arm #N` for this suspend's arm
   number (`drivers/mfd/s2mps18-acpm.c:409`), or from `irq_stats`' `alarms` counting up across
   the try (`:968`).

Crumbs after fix4: at most 12 per deep cycle. The order is 26.10.2's, with `dat` changed and
`tick` added:

| Step | Where (27a57c740) | Fields |
|---|---|---|
| `dat` | `:1855`, after the DAT retry | `left=` the banks still wrong; **`aprtc=read`** (the AP RTC read follows) or **`skip`** |
| **`tick`** | `:1857`, AP RTC armed and its APB clock back | `aprtc=+` the ticks since the arming, **`ticcksel=`** RTCCON's TICCKSEL (4 = 2048/s) |

Tests and build:
- **`e9810-sleep-test.sh`**: 849 checks, 0 failures. Undo scenarios unchanged in number (15
  crumb, 39 AP RTC), with more checks:
  - armed AP RTC: the order `...,cal,dat,tick,wdt,sys,rtc,done`; `dat left=0 aprtc=read`;
    `tick aprtc=+7800 ticcksel=4` (15 s), `+a000` (20 s), `+0` (early return). The CURTICCNT
    read happens with seven crumbs written (`dat` is the seventh), and CL0 with eight;
  - TICCKSEL 0 (RTCCON 0x100): `tick aprtc=+7800 ticcksel=0`, and the 26.8 line's `-1 ms`;
  - not armed, or the CAL exit failed: `dat ... aprtc=skip`, no `tick`, no AP RTC access;
  - structure: in `e9s_deep_exit()`, the gate, `dat` with read/skip, `if (tick)`, the `tick`
    crumb with the one CURTICCNT read and TICCKSEL, as the helper's last lines; four crumbs in
    the helper.
- **Mutants** (`/mnt/ssd/deepret-a-fix3/fix4-mutants.py`, outside the tree): 12 of 12 killed by
  the suite, and all 12 by the undo test alone. They cover: `dat` after the read; `aprtc=` always
  `skip`, always `read`, or swapped; no `tick` crumb; the read with the APB flag set or without
  the alarm armed; the ticks not since the arming; `ticcksel` fixed at 4 or from the wrong field;
  no `dat`; `dat` and `tick` before the DAT retry. The last two replace fix3's M10/M11/M15/M16,
  whose patterns name the replaced code (`fix3-mutants-f4.log`: those 4 report BAD PATTERN; the
  other 13 are killed).
- **W=1 clean:** `exynos9810-sleep.o`.
- **Image** from 27a57c740 (`make O=/mnt/ssd/r13-sol-out ARCH=arm64 LLVM=-18 -j2 Image`, config
  31502178 unchanged):
  - Image `3ed07d36b498d68a1f23939fa0fc5b2651d42405c6c95f8225399406c42847be` (33808392 bytes);
  - vmlinux `fcb617ea894c5ffc4eab5f368ded58b80d4a2a424820130a395b69d4bc75e8df`;
  - System.map `d9415abc7f36d4f48b882c956531be21433a7710a4334405000c67e5b14bed9d`.
- This supersedes 26.10.3's Image. The sleepu DTB stays 83a66b3d. Build only, not run.

## 27. r25: still dark after `smc`; what 4.9 does around SYS_SLEEP that 6.12 does not (2026-11-27)

Analysis only. Branch `deepdark-a` from 9d586e41c carries this section and no code. K49 = gekko
`/root/crownlte-hid-kernel`, DT49 = its `exynos9810-crownlte_eur_open_26.dts`.

### 27.1 What r25 showed

r25 ran deepret-a: Image 3ed07d36 (from the tree that became 27a57c740), sleepu DTB 83a66b3d, recovery
02ae805d. The evidence is read only on the PC, in
`tools\trial-romram-20261104\int16-sleepu-r25-run-20261127-083618\`: `pstore\pmsg-ramoops-0`,
`hang-state.txt` and `reset-reason-after-hang.txt`.

- Step 1 (s2idle 15 s): PASS, `suspended 14081 ms`, `wake irq 84 s2mps18-irq`.
- Step 2, try 1 (deep). Every entry line came as designed:
  - `deep request: deep allowed (BC_STATUS 129, OTG host 0, ...)` at 202.330 s;
  - TMU `AP_SUSPEND #1 (cp_state 0) ... -> ack`;
  - `PMIC IRQ wake armed for this suspend #2 (irq 84, gpa0-1)`;
  - `s3c2410-wdt ... kept armed, timeout 80 s`;
  - BT `BT_WAKE 1 -> 0 (reads 0)`, `UART deep suspend: UCON 0xf3c5 -> 0xf3c0`, `USI deep stop ... read
    back 0x4`, `RC0 suspend-noirq power-off`;
  - the AP RTC armed: `BCDSEC 0x53 + 20 s -> ALMSEC 0x13, RTCALM 0x41`;
  - `deep: wake status clear: 0x80000001/0x0, write 0 -> 0x0/0x0`;
  - `exynos9810 EINT wake: PMU 0x60c 0x0 -> 0x37eb7e39`, the analog filters.
- The crumbs: `crumb: deep 2 enter ... syscore suspend done`, then `crumb: deep 2 smc ...
  0x60c=37eb7e39 0x610=d00f6e7c stat=0/0 INFORM=4 wdt=80s`. Nothing after `smc`.
  0x610 is DT mode 8 (0xd00f7e7e) with bit 1 cleared (the trial AP RTC) and bit 12 read as 0.
- Dark for about 26 minutes: no PMIC RTC wake at +15 s, no AP RTC wake at +20 s, no CL0 reset in 80 s.
  The owner's short Power tap did nothing. Power + Vol Down did it: `PMIC_PWRONSRC = 0x08 MRST`.

### 27.2 The two facts that place the stop

- **r12-r23 already proved the per-core resume, on CPU0.** Every early deep try logged `deep cycle:
  slept psci=0 ... 0 ms` (24.1). `slept` means that `cpu_suspend()` returned 0, which it does only
  through `cpu_resume`. The APM took CPU0 down on the GRP2 event and saw the wake status already
  set. It ended the sleep, and EL3 warm-booted CPU0 into `cpu_resume`. `__cpu_suspend_exit()` and
  `.enter` then ran to the end: the same code, PSCI arguments and context that r25's `ret` crumb
  follows.
  - So the PSCI call, the entry point, the saved context and the cache state work on 6.12. So do
    EL3's warm boot of CPU0 and the kernel's C code up to the `ret` crumb.
  - (6.12 never puts CPU0 into C2, `c2-s2.md:40`. These cycles are the only CPU0 proof, and they
    are enough for the kernel side.)
- **r24 and r25 are the only tries with no wake pending at the call.** They are the only ones in
  which the APM went on past CPU0's power-down to its SoC-level sequence
  (`soc_sequencer_sleep_down[]` and `_up[]`, K49 `flexpmu_cal_system_exynos9810.h:2641-2714`),
  and in which EL3 resumed after a system power-down.
- Three independent inputs failed together:
  - the PMIC alarm: an EINT on gpa0-1, WAKEUP_STAT bit 0;
  - the AP RTC alarm: a direct PMU input, bit 1, unmasked for this cycle;
  - the power key: an EINT on gpa2-4.

  This is not one input or the EINT path.
- **So the stop is in firmware code that only a full SYS_SLEEP runs:** the APM's SoC-level down
  sequence (stalled), the sleep itself (no wake serviced), the APM's up sequence, or EL3's
  system-level resume.
  - No kernel instruction runs in that span, and the kernel's arguments to it are 4.9's (26.3).
  - What 6.12 can differ in is the state of the SoC that the firmware meets: 27.3, rows marked
    DIFFERENT.

### 27.3 4.9 against 6.12, from the suspend to the SMC and from the return to C

Rows that match are listed briefly. The rows that differ are given in full.

| Step (4.9, K49) | 6.12 (deepret-a / deepdark-a) | |
|---|---|---|
| PM_SUSPEND_PREPARE: cpufreq domains pinned to the CAL resume rate (`exynos-acme.c:436-464`, `:496-503`) | `cpufreq_generic_suspend`, `suspend_freq = resume_khz` (`exynos9810-acpm-cpufreq.c:548`, `:787`) | present |
| **PM_SUSPEND_PREPARE: Trustonic SWd sleep handshake.** `suspend_notifier()` -> `mc_scheduler_suspend()` (`drivers/gud/gud-exynos9810/MobiCoreDriver/main.c:282-292`). It sets the MCP flag `sleep_req = MC_FLAG_REQ_TO_SLEEP` (`nq.c:481-484`) and schedules the SWd until it reports `ready_to_sleep` (`nq.c:491-497`, `scheduler.c:75-120`). At boot the same driver ran MC_FC_INIT and the MCP setup. | **Absent.** The SWd is never initialised: DT `/tee` is disabled (`exynos9810-crownlte-romram-v23a.dts:1213-1217`), r25's boot reads `Trustonic TEE absent`, and ROM-RAM PID1 refuses a `/tee` node. The SWd is still the one sboot started, with no MCP buffer. | **DIFFERENT** |
| **Device suspend with a PC USB host.** 4.9 never gets here: the gadget-on path takes the `dwc3-otg` wakelock and only gadget-off releases it (`drivers/usb/dwc3/otg.c:369`, `:414`, created `:831`). With a host attached, 4.9 does not suspend at all. With a charger only, it sleeps with the gadget off: core exited, PHY off, and the USB LDOs off with it (`otg.c:410-413`, `ldo_manual_control`). | The trial switch `samsung,trial-deep-on-usb-host` (`exynos9810-sleep.c:2787`, `:2831`) lifts the veto. dwc3 soft-disconnects and exits its core (`drivers/usb/dwc3/core.c:2514-2523`). the sleep driver's syscore suspend refuses unless the USB and UFS PHYs read isolated (`e9s_syscore_suspend()`, `exynos9810-sleep.c:2256-2261`; r25 passed it). VBUS and the host stay on the connector, and no 6.12 driver switches the USB LDOs. FSYS0 (USB30DRD, UFS_EMBD) is then powered down by the APM with a wait (`flexpmu_cal_system_exynos9810.h:2644-2645`). | **DIFFERENT** (all of s1c-r4, s1c-r7, r24 and r25 ran with the cable in) |
| suspend_late: devfreq MIF and INT send the FVP sleep flag on ch 1, `<type, 0, DATA_INIT, RELEASE>`, then force the suspend rate (`drivers/devfreq/exynos/exynos-devfreq.c:1946-1976`, ops `:2489`) | The same message and rate (`drivers/devfreq/exynos9810-acpm-devfreq.c:478-499`), but at `.suspend` (`:515`), not `.suspend_late`. No `FVP sleep flag failed` line in r25. | present, earlier phase |
| TMU AP_SUSPEND on ch 12 (`drivers/thermal/samsung/exynos_tmu.c:1670-1720`) | present (r25: `AP_SUSPEND #1 (cp_state 0) ... ack`) | present |
| PMIC suspend_late: `enable_irq_wake` and `disable_irq` of gpa0-1 (`drivers/mfd/s2mps18_core.c:543-555`). Regulator suspend: ADC_EN off (`drivers/regulator/s2mps18.c:1369-1380`). | IRQ wake present. No ADC write, because 6.12 has no PMIC writes outside the RTC policy. | wake present; ADC minor |
| Non-boot CPUs: `cal_cpu_disable`, plus `cal_cluster_disable` for the last core of a cluster (`exynos-powermode.c:708-719`) | `exynos9810-sleep.c:624-626` | present |
| **syscore: the CP gate.** `exynos_check_cp_status()` = PMU 0x38 != 0, else "sleep canceled by CP reset" (`exynos-pm.c:293-297`, `exynos-pmu.c:172-177`). On 4.9 the modem is always booted (`drivers/misc/modem_v1/modem_ctrl_ss310ap.c:281` `exynos_cp_init`, `:326` CP power on and start) and sleeps on its own. So 4.9 enters SYS_SLEEP only with a powered, running CP. | The gate is present (`exynos9810-sleep.c:2231-2233`) and passes with CP_STAT 1. But the CP is powered and held in reset by sboot, never started: CENTRAL_SEQ_CP config 0x10000, status 0 (suspend-s0.md S0a), and it is the standing MIF requester 0x10 since boot (suspend-s1.md 3.6 b). The firmware sees a CP that is on and never answers. | **DIFFERENT** |
| syscore: USBL2 mode only for an OTG host (`exynos-pm.c:299-313`, `otg.c:721-727`) | mode 8 | same (no OTG host) |
| syscore: IDLE_IP all ones (`exynos-powermode.c:187-197`, `:342-349`); 0x60c from the wake EINTs, plus DT mode 8 for 0x610, 0x614, 0x618 and 0x644 (`:632-643`, DT49 `:4916-4934`); `cal_pm_enter(8)`: INFORM 4, save list, GRP2 enable, GRP1 clear, EVENT_INT_EN_GRP2 (`pmucal_system.c:15-50`, `flexpmu_cal_system_exynos9810.h:125-129`) | The same values and tables (26.3). 0x610 bit 1 is cleared for the trial AP RTC, which adds a wake source. | same |
| syscore: CL0 watchdog pet and save (`s3c2410_wdt.c:1036-1049`) | kept armed, pet in `.enter` | same intent |
| **GPIO power-down states.** DT49 has 160 `samsung,pin-con-pdn` entries. The SoC applies them when the APM's sequence switches the pads (`GPIO_MODE_FSYS0_CONFIGURATION` and `GPIO_MODE_CONFIGURATION`, `flexpmu_cal_system_exynos9810.h:2644`, `:2650`). | The sleepu DTB has 9. Every other non-alive pad takes the PDN state it had at reset (22.2: gpg1-0). | **DIFFERENT** |
| `.enter`: `arm_cpuidle_suspend(133)` -> CPU_SUSPEND `0xc4000001`, `0x03000000`, `cpu_resume`, 0 (`exynos-pm.c:368`, `drivers/firmware/psci.c:446-475`). Around it, MIF debug reads (`:361-362`, `:373-383`). | `e9s_finisher()` (`exynos9810-sleep.c:1863-1871`) with the same arguments; no MIF debug reads | same (the reads are debug only) |
| Resume address, INFORM | 4.9 writes none for sleep (26.3). 6.12 writes INFORM2 and INFORM3 only at restart and power-off (`exynos9810-diagnostic-restart.c:219-222`, `:521-522`), as 4.9's reboot path does. | same |
| DRAM the firmware owns | 6.12 reserves every enabled 4.9 reservation. 4.9's `tima_region` and `rkp_region` are `status = "disabled"` (DT49 `:49-55`, `:159-165`; TIMA, RKP and UH are off in its `.config`). | same |
| ACPM plugins: `plugins_init()` attaches every `stay_attached` plugin, the TMU one from a file at its table base (`acpm/acpm.c:94-172`) | Same table. TMU loaded at 0xd800, DVFS FVMap validated (r25 boot) | same |
| After the return: CAL exit or earlywakeup first (arch_initcall syscore, `exynos-pm.c:318-323`, `:640`) | in `.enter` right after the return (26.9) | same order |
| sec_debug / exynos-snapshot: `exynos_ss_pmu()` logging (`pmucal_system.c:20`, `:47`) | absent | logging only |

**The ACPM channels.** 6.12 quarantines 3, 8, 9 and 10 (r25 boot: 3 for its tx queue; 8, 9 and 10 for
their element size of 2).
- Every 4.9 ACPM user takes its channel from DT, and no K49 call uses a fixed number:
  - 1: devfreq MIF and INT, and the DVFS manager (DT49 `:9251`, `:9273`, `:10336`);
  - 2: PMIC (`:8725`);
  - 4: framework (`:9195`);
  - 5: acpm_dvfs (`:9226`);
  - 11: s2d (`:9231`);
  - 12: TMU (`:10672`).
- So **4.9 never touches 3, 8, 9 or 10**, on this path or any other. The quarantine is not a
  difference.

### 27.4 What `smc` present and `ret` absent proves

- `e9s_crumb()` writes the line into the ramoops console zone and then runs `mb()` (dsb sy)
  (`exynos9810-sleep.c:1716-1736`).
  - The ramoops node has no `unbuffered`, so the zone is mapped write-combine (memtype 0,
    `fs/pstore/ram.c:671`, `ram_core.c:410`, `:434-435`).
  - Write-combine is Normal non-cacheable: there is no cache line to clean, and the dsb drains the
    write buffer.
- `smc` took exactly this path and survived 26 minutes and the MRST. Its text is intact; only a few
  bits decayed elsewhere in DRAM.
  - A `ret` written after the return would sit in the same DRAM, and nothing writes after it.
  - 4.9 reads the zone read only.
- **So the `ret` crumb never executed.** That is not a formal proof:
  - A wake that brought DRAM back broken would lose the write. But the kernel runs from DRAM, so
    it would stop at once too.
  - "Never reached C" is too strong. `__cpu_suspend_exit()` and the tail of `cpu_suspend()`
    (`arch/arm64/kernel/suspend.c:44`, `:97`) run before the crumb. r12-r23 prove that both work on
    CPU0 (27.2).
- Read it as: **after the SMC, execution never came back to the kernel, or died in the few C
  lines that r12-r23 already proved.**

### 27.5 Ranking

1. **Firmware: the APM's SoC-level sequence or EL3's system resume, run on a state that 4.9 never
   hands it.** Most likely (27.2). The candidates within it, in order:
   1. **The CP powered and held in reset, never started** (27.3).
      - For: it is the only subsystem the firmware sees in a state 6.12 cannot make 4.9-like. 4.9
        sleeps only with a powered CP (it refuses CP_STAT 0), and that CP is always booted. This
        one holds MIF (0x10), so every r24 and r25 sleep took the firmware's MIF-held branch with
        a CP that never answers.
      - Against: the exported SoC and MIF tables have no CP step. "MIF blocked" is a normal 4.9
        sleep (CP awake, `exynos-pm.c:376-377`).
      - No cheap test: the 4.9-shaped state is a booted modem. Powering the CP off is not 4.9's
        sleep state, because 4.9 refuses CP_STAT 0.
   2. **A PC USB host on the connector** (the trial switch).
      - For: 4.9 never sleeps with one. FSYS0 holds USB30DRD, and the APM powers it down with a
        wait. The USB LDOs stay on, where 4.9 has them off.
      - Against: the USB and UFS PHYs are isolated and the controller has exited, as in 4.9's
        charger sleep. A charger also leaves VBUS on.
      - **The only candidate that can be removed without code.**
   3. **The Trustonic SWd never initialised, so it gets no sleep handshake.**
      - For: EL3's system-level suspend and resume may call into the secure OS.
      - Against: CPU_OFF, CPU_ON and r12-r23's CPU0 power-down and warm boot all work with this
        same uninitialised SWd.
      - Not testable on the ROM-RAM vehicle (PID1 refuses a `/tee` node).
   4. **The GPIO power-down states, 9 against 160.**
      - For: a concrete difference that the down sequence itself applies.
      - Against: no 4.9 PDN entry is known to sit on a path the SoC needs to wake. 22.2 showed
        only device-level effects.
2. **A wake that never reached the PMU.** Low. Three independent inputs failed together, and the
   wake masks and filters are 4.9's.
3. **Kernel code between EL3 and `ret`.** Low. r12-r23 ran it on CPU0 (27.2).
4. **PSCI power_state, entry point, context, cache or MMU state.** Lowest. These are identical to
   4.9 (26.3) and proven by r12-r23.

CL0's silence does not split 1 into "stalled in the down sequence" and "asleep, never woken".
- The block is reset by a completed TOP power-down (26.4).
- Whether the PMU honours a watchdog reset while its sequence is in a transition is not in the
  sources (suspend-s1.md 3.7).

### 27.6 Proposal

**Fix (4.9-shaped, no code): deep only without a USB host.**
- The next attended run re-runs **the r25 pack as it is** (recovery 02ae805d). The owner unplugs
  the cable after step 1's s2idle PASS (about 115 s) and before the deep step (about 200 s).
- The crumbs, the plan lines and pmsg need no cable. With no VBUS there is no veto and no MUIC
  host hold, so the deep step runs the same code as r25.
- Readings:
  - **The phone comes back by itself.** 27.5 1.2 is the cause. That is a trial-only problem: the
    daily DT keeps 4.9's veto and host hold. Deep trials then go cable-out, or use a sleepu DT
    without `samsung,trial-deep-on-usb-host`.
  - **Dark again with `smc` last.** 1.2 is out. 1.1, 1.3 and 1.4 remain. Then decide:
    - port the 4.9 PDN table (1.4: DT only, about 150 entries, 4.9-shaped);
    - or the CP boot (1.1: the modem_v1 and secure CP boot port, large);
    - or a vehicle that can start the TEE (1.3).
- Optional hardening, not built (it needs a new DTB and pack): a sleepu variant without
  `samsung,trial-deep-on-usb-host`. A forgotten unplug then gives no deep sleep (the host hold, as
  on 4.9) instead of a dark phone.

**Crumbs.** No AP-side crumb can split 1.1 from 1.4.
- After the SMC the AP runs nothing until EL3 hands it back, and only DRAM survives the MRST.
- A marker at the `cpu_resume` entry would add nothing over r12-r23.
- A read-only `pre` crumb (the CP sequencer status, the FlexPMU MIF requester) would only repeat
  the S0a and S1 values.
- The split has to come from the run design above: one candidate removed per attended dark try,
  the cheapest first.

**Not proposed.**
- Powering the CP off (4.9 refuses sleep with CP_STAT 0).
- Any PMIC, charger, firmware or NVM write.
- A change to the quarantine (27.3).

**Implemented: nothing.** The fix is a run procedure. Every code item is either not small (CP, TEE)
or not decisive (the crumbs). The Image stays 3ed07d36 (26.11), the DTB stays 83a66b3d and the
pack stays r25's. There are no tests to run: this branch changes only this file.
