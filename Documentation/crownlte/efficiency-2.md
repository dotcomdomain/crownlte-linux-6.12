# Efficiency 2: real s2idle, the MUIC path poll, MCT local timers, periodic wakeups

Branch `crownlte-eff-2` from `crownlte-integration-13` d25685abe (Sol-approved). It follows
`efficiency-1.md` section 8 ("what is left"), `integration-11.md` R10/R11 and `integration-13.md`
section 12. Build-only: nothing here ran on the phone.

| # | Item | Result |
|---|---|---|
| 1 | s2idle was ordinary idle (`enter_s2idle = NULL`) | **real s2idle**, DT opt-in `samsung,s2idle` on the cpuidle node, in both eff2 DTBs |
| 2 | MUIC path-switch poll: a 2 s normal timer | **deferrable 2 s poll + 5 s normal backstop**; normal 2 s while a VBUS change settles; CONTROL1 retried on failure |
| 3 | MCT local timers for the big cores | **not done**: not clearly safe with the C2 record and fault paths (section 3) |
| 4 | other periodic wakeups on the daily path | **grip debug work** stops while the grip is disabled; the rest are kept, with reasons (section 4) |

## 1. Real s2idle (`drivers/cpuidle/cpuidle-exynos9810.c`)

**4.9.** 4.9 never used s2idle. Android autosleep (`PM_AUTOSLEEP=y`) always suspended to `mem` =
SYS_SLEEP (`exynos-pm.c` `suspend_valid_only_mem`), and its cpuidle driver
(`cpuidle-exynos64.c`) had no `enter_freeze`. On 6.12, s2idle is what the sleep-1 arbiter runs
whenever it vetoes deep: USB host or OTG attached, UFS/display/TMU gates, faults, backoff. A
phone charging from a PC therefore spends its whole sleep in s2idle.

**Before (int13, R11).** The C2 state had `enter_s2idle = NULL`, so `cpuidle_enter_s2idle()`
found no state. Every CPU ran the ordinary idle path in the s2idle loop. The tick was not frozen,
timekeeping never stopped, and every timer and non-freezable work kept running:
- the C2-LOST scan every 2 s, which pinged the big cores in C2;
- the MUIC poll, the thermal polls and the battery monitor;
- the LITTLE cluster only had WFI.

**Change.** With `samsung,s2idle` on the cpuidle node:
- **C2 gets `enter_s2idle = e9810_enter_c2`**, the same gated entry as run-time idle: arm mask,
  quarantine, LITTLE limit, WFI fallback. s2idle uses C2 exactly where run-time idle may: the
  big cores once armed (45 s). LITTLE C2 stays parked: it keeps the driver bit and
  `find_deepest_state()` skips it.
- **Each cluster gets one more state, `WFI-S2I`.** It is plain WFI with `->enter_s2idle`, exit
  latency 1 µs (`find_deepest_state()` skips 0) and target residency 0x7fffffff µs, so no
  governor ever picks it. It is the deepest safe state for a CPU whose C2 is not armed: CPU0,
  LITTLE, and the big cores before arming or after a quarantine.
  - It is held off through the driver bit (`e9810_take_gate()`).
  - A PM notifier opens it at `PM_SUSPEND_PREPARE` and closes it at `PM_POST_SUSPEND`
    (`e9810_s2i_gate()`). Only the driver bit changes, so `stateN/disable` from sysfs cannot
    enable it.
- Upstream `enter_s2idle_proper()` then runs on every CPU. It freezes the CPU's tick
  (`tick_freeze()`), and the last CPU to freeze calls `sched_clock_suspend()` and
  `timekeeping_suspend()`. That suspends timekeeping and shuts down the MCT G0 broadcast device
  (`tick_suspend_broadcast()`). The first CPU to wake resumes both (`tick_unfreeze()`).
  - The core does not call `tick_broadcast_enter()` for s2idle: the local tick is frozen
    instead, so a big core in C2 needs no broadcast.
  - `e9810_enter_c2()` reads `jiffies` (frozen, only a value) but no ktime, so it is safe with
    timekeeping suspended.
- Without the property, nothing changes (int13 behaviour).
- If a cluster did not register, or the PM notifier failed, s2idle falls back to int13
  behaviour: `tick_freeze()` needs every online CPU, so the CPUs that do freeze stay
  consistent.

**Consequences.**

| Area | Effect |
|---|---|
| Wakeups in s2idle | **none from timers**. Only wake IRQs (power key, PMIC RTC alarm, the other armed wake sources) end s2idle, as on 4.9 in SYS_SLEEP. The C2-LOST scan, MUIC/thermal/battery polls, the ACPM log and lockup-detector hrtimers do not run while frozen. LITTLE sits in WFI with no tick, big in C2. |
| Timekeeping | CLOCK_MONOTONIC stops during the frozen part, as in deep. BOOTTIME/REALTIME get the sleep time from rtc0 at resume (`rtc_resume()`), 1 s resolution: the arch counter is not suspend-nonstop (`arm,no-tick-in-suspend`, sleep-1 G13), so `timekeeping_resume()` leaves the injection to the RTC. Before, s2idle injected about 0 because monotonic ran. |
| C2-LOST detector (int11 R10) | no scan and no pings while frozen (jiffies stop). The stage timestamps (`e9810_fw_jiffies`) do not age across the freeze, so a core that slept in C2 is not suspected. `s2idle_enter()` kicks every CPU at the wake, the big cores leave C2, and a core that does not come back is caught by the next scan (≥ 1 s + ping), as at run time. R10's per-scan pings of the big cores in s2idle are gone with the opt-in. |
| ROM-RAM PID1 600 s deadline (int11 section 12 row 13, int13 section 8) | **s2idle no longer counts** (CLOCK_MONOTONIC stops; before, it counted). Trial timelines: an s2idle test (T1) no longer eats PID1's budget, so the boot does not restart right after a long s2idle; plan its wall-clock length freely, as for deep. |
| sleep-1 arbiter | unchanged: it decides deep vs s2idle before anything is suspended, and records cycles with `boot_ms()` (BOOTTIME, corrected by rtc0 at resume). Its `.end` runs after the device resume. |
| CL0 watchdog | unchanged: stopped by its suspend in s2idle (sleep-1), so frozen timekeeping cannot starve its petting. |
| idle-stats windows (eff-1) | jiffies-based. A window that contains an s2idle stretches in wall time, as with deep (int11 section 12 row 10). The trial runs no sleep inside the windows. |
| MUIC VBUS during s2idle | not seen while frozen (no MUIC interrupt, G-USBC-IRQ). The resume polls at once (section 2). |

**Expected effect.** In s2idle the timer-driven wakeups go to zero:
- the big cores' 0.5 pings/s each from the C2 scan;
- CPU0's MUIC, thermal (about 1/s), ACPM log (2/s) and battery polls;
- every CPU's 4 s lockup-detector hrtimer;
- every tick on LITTLE.

Only interrupts remain. This is the largest win for USB-attached sleep: 4.9 slept in SYS_SLEEP
there, but 6.12 vetoes deep with a host attached.

**Risks.**
- Never run on hardware:
  - the first `timekeeping_suspend()` from the s2idle path on this port (deep already used it
    through syscore in sleep-1, also unrun on hardware);
  - the MCT broadcast shutdown/resume through the tick core;
  - a big core in C2 for the whole s2idle, woken only by `s2idle_enter()`'s kick or a wake IRQ.
- BOOTTIME accuracy across s2idle drops to rtc0's 1 s, as in deep.
- A wakeup that relied on a kernel timer firing during s2idle no longer happens. That is the
  upstream s2idle contract: an alarm must be an RTC alarm, and the alarmtimer driver programs
  rtc0.

**Test plan.** Run the int13 T1 s2idle test on the eff2 trial pack, then:
1. Read `/sys/devices/system/cpu/cpu*/cpuidle/state*/s2idle/{usage,time}`. Expect WFI-S2I
   (state 2) on cpu0-3, C2 (state 1) on cpu4-7 after 45 s, usage +1 per s2idle.
2. Wake with the power key, then check `dmesg`: no C2-LOST, `PM: suspend exit`.
3. Check that `cat /proc/uptime` vs RTC shows monotonic did not advance during the sleep.
4. Check that `/sys/power/suspend_stats` counts the success.

## 2. MUIC path-switch poll (`drivers/soc/samsung/exynos9810-max77705-muic.c`)

**4.9.** The MUIC interrupt (UIC_INT/CC_INT) re-applied CONTROL1 on attach. Here that interrupt
is gated (G-USBC-IRQ, owner gate). This poll is the only way a VBUS return is seen, and adb must
never depend on the USB-C part (hw-4 design).

**Before.** A whole-second normal 2 s timer (eff-1): 0.5 wakeups/s of an idle CPU, with or
without a cable. A failed CONTROL1 write was logged but the VBUS edge was consumed, so adb stayed
dead until the next replug.

**Change.**
- **Steady state.** A **deferrable** poll every `poll_ms` (2 s), plus a **normal backstop** poll
  `MUIC_BACKSTOP_MS` (5 s) out that every poll pushes back.
  - The deferrable poll runs at the next tick of a busy CPU and never wakes an idle one.
  - While the system runs, it keeps the backstop from firing.
  - On a fully idle CPU the backstop bounds the wait.
  - With the 4 s per-CPU lockup-detector work, the deferrable poll usually runs every ≤ 4 s even
    at idle, so the backstop rarely fires.
- **A VBUS change being settled** (a BC_STATUS change, `MUIC_EDGE_POLLS` = 3 polls) or **an owed
  apply**: a normal timer at `poll_ms`, with the deferrable poll cancelled. No deferral while a
  VBUS change is pending.
- **CONTROL1** is applied in the poll that sees VBUS return.
  - On an I2C failure it is retried `MUIC_SET_TRIES` (5) times at 2 s.
  - r1 (Sol R1-S2): after that it **stays owed** with a backoff of 4, 8, 16, 32, then 60 s
    (`MUIC_SET_BACKOFF_MAX_MS`). It is never given up while VBUS is present, and recovers
    without a replug once I2C works again.
  - One error line when the backoff starts, and one info line when a late apply succeeds.
    The failed writes keep their own unlimited error line, at most one per 60 s.
  - VBUS dropping cancels an owed apply.
- **Resume** polls at once, for a cable plugged during a sleep. r1 (Sol R1-S1): if VBUS is
  present at that poll, an apply is owed, with the same retry rules. An unplug and replug
  entirely inside a frozen s2idle can leave BC_STATUS at its old value while the MCU dropped
  CONTROL1. If the BC_STATUS read fails, the check stays pending on a normal 2 s timer.
  - Re-applying an already-set CONTROL1 is harmless.
  - The routine `CONTROL1 <=` line is now limited (`muic_apply_ll`, 32 lines), because every
    resume with a cable re-applies it.
- **Teardown** sets `polls_stopped` under `poll_lock`, then cancels both works synchronously.
  Every poll checks the flag first, so neither work re-arms the other.
- **Not folded into the USB-C machine:** that exists only with `samsung,typec-roles`, and adb
  must not depend on it.

**How promptly a VBUS return is seen:**
- within `poll_ms` (2 s) + ≤ 1 s rounding while the system runs (screen on, or any task on that
  CPU);
- within `MUIC_BACKSTOP_MS` (5 s) + ≤ 1 s when the CPU is fully idle;
- at once after a resume, also after an unplug and replug inside the sleep (r1).
The switch is re-applied in the same poll (+20 ms MCU answer). A failing MCU is retried for as
long as VBUS is present, at most 60 s apart (r1).

**Expected effect.** At most 0.2 wakeups/s instead of 0.5 on an idle CPU, and typically about 0
extra, because the deferrable poll rides the existing 4 s per-CPU lockup-detector wake.

**Risks.**
- The worst case for a replug seen while idle goes from 2-3 s to 5-6 s.
- Two works share one poll body, serialised by `poll_lock`. A backstop and a deferrable poll
  that both expire run one after the other: the second sees no change.

**Test.** The hw-4 typec model (it compiles the real driver) has a new scenario `path_poll`. It
checks after every poll:
- steady arming: deferrable at `poll_ms`, normal backstop at 5 s;
- idle: only backstop polls, 5 s apart;
- a VBUS return while idle: seen and applied within the backstop;
- the edge window: normal timer, no deferral, then back to steady;
- busy: the deferrable poll every 2 s;
- two failed CONTROL1 writes: retried and applied;
- r1 (Sol R1-S2):
  - all five fast attempts fail, then the backoff runs at exactly 4, 8, 16, 32 and 60 s, and
    the apply succeeds at the 60 s attempt with VBUS still present;
  - a dead MCU over 300 polls: always owed, never more than 60 s apart, until VBUS goes away;
- `poll_ms` 0 stops both polls, and resume restarts them;
- remove: both cancelled, no re-arm.

r1 adds the scenario `path_sleep` (Sol R1-S1). With VBUS present and CONTROL1 applied, the
sleep sees an unplug, the MCU dropping the switch, and a replug, with no poll running and
BC_STATUS back at its old value. Each case is then checked at the resume:

| Case at the resume poll | Expected |
|---|---|
| plain | CONTROL1 re-applied |
| BC_STATUS read fails | the check stays pending on a normal timer and applies at the next poll |
| first two writes fail | applied at the third poll |
| unplugged during the sleep and still out | nothing applied |
| no cable before or after | nothing applied |

## 3. MCT local timers for the big cores: not done

**4.9.** Every CPU ticked on its own MCT local timer (L0-L7, SPI 470-477), so there was no
broadcast.

**6.12 today.** A big core in C2 wakes for a timer through CPU0: the MCT-G0 SPI on CPU0, then
`IPI_TIMER`.

**Why not now.** It is not clearly safe with the existing C2 record and detector:
- The local-timer machinery (`samsung,mct-local-timers`, `exynos9810_mct_local_takeover()`) is
  built around LITTLE C2:
  - the takeover is requested only for the LITTLE CPUs cpuidle arms, and `exynos9810-mct-bc.c`
    explicitly drops CPU0 and the big cores from the request;
  - it is persisted as a local-timer session (`LT_ARMED`) in the C2 record page;
  - a local-timer fault turns **LITTLE** C2 off and quarantines **LITTLE** (`E9810_QF_LTIMER`).
- Using it for the big cores needs:
  - a big-core takeover request at the big arming;
  - the record's session and fault semantics for big (a fault must turn big C2 off and
    quarantine big, a new flag);
  - the detector's local-timer gating for big;
  - a hardware trial on the Mongoose cores, which have never run on an MCT local timer.
  That changes the S0 safety chain (record format and quarantine), not a DT switch.
- **Gain:** CPU0 is never in C2, so the broadcast costs CPU0 WFI exits plus IPI latency, not a
  C2 exit.

**Next step.** Measure first: in the eff-1 idle-stats windows, look at `IPI Timer broadcast
interrupts` per big core and the `mct` G0 interrupt rate on CPU0. If they are significant, design
the big-core session and fault semantics as their own Sol-reviewed change.

## 4. Other periodic wakeups on the int13 daily path

Swept: every timer arming site in the files int13 changed since eff-1, plus the eff-1 table.
"Normal" = wakes an idle CPU.

| Source | File:line | Period, type | 4.9 | Decision |
|---|---|---|---|---|
| grip sensor debug work (SX9320: IRQ_ENABLE restore, resync of a stuck edge IRQ, factory sampling) | `drivers/input/misc/crownlte-sx9320.c:765-814` | 2 s, normal, **also while the grip is disabled** (every step needs it enabled) | 2 s unconditionally, pinned to CPU1 (`sx9320.c:1335`) | **changed**: re-armed only while enabled; `sx9320_set_enable(on)` re-arms it; probe (20 s) and resume (1 s) run it once. Saves 0.5 wakeups/s while the grip is off (no RIL client, e.g. no modem). Enabled: 4.9 cadence. |
| MUIC path-switch poll | `exynos9810-max77705-muic.c` | 2 s normal | IRQ | **changed** (section 2) |
| C2-LOST detector | `cpuidle-exynos9810.c` `e9810_detect` | 2 s on CPU0, highpri, pings big cores in C2 > 1 s | — | **kept**: S0 safety chain, CPU0 never in C2. With eff-2's s2idle it no longer runs in s2idle. |
| TMU zone polling ×4 | thermal core | 1 s, rounded (eff-1) | BIG polled, the rest IRQ | **kept**: no TMU interrupt here, thermal safety |
| ACPM log poll + timestamp | `acpm_ipc.c` | 500 ms, freezable wq | the same | **kept** (parity; the APM log times need < 0.68 s spacing) |
| SSP debug timer | `ssp_debug.c` | 5 s, stopped across suspend | the same | **kept** (parity) |
| MAX77705 battery monitor | `max77705-ro-battery.c` | 30 s (10 s on cable) | sec_battery polling | **kept** |
| USB-C idle poll | `exynos9810-max77705-muic.c:1130-1132` | 500 ms **deferrable** | IRQ | already deferrable (hw-4) |
| USB-C source poll | `:1093` | 100 ms normal, only as source (G-OTG closed: never) | IRQ | bounded by the session |
| S Pen full-scan / PDCT works | `crownlte_w9018.c:501,946` | event-driven one-shots; PDCT backoff 1-32 s only on an IRQ storm | the same | kept (not periodic) |
| touch screen work | `sec_ts_y771.c:2021,2031` | retries with backoff only after a failure | — | kept |
| haptics hrtimer | `crownlte-max77705-pmic.c:412` | one per vibration | — | kept |
| NFC bootloader work | `crownlte-sec-nfc.c:411` | G-NFC-BL self-test only | — | kept (owner gate) |
| UFS RTC update | `ufshcd.c:8580` | one-shot: `rtc_update_period = 0` (`:8610`) | — | not periodic |
| SD card detect | `exynos9810-crownlte-hw3-sd.dtsi:107` `cd-gpios` (gpa1-5, EINT) | GPIO interrupt, no MMC poll | IRQ | not periodic |
| DPU rate measurement, panel status | `decon_drv.c:1313`, `panel_bright.c:426` | diagnostic one-shots | — | not periodic |
| eff-1 items | Mali metrics (parked), KFENCE (deferrable 500 ms), S2 session watch (deferrable) | — | — | as eff-1 |

## 5. Build, tests, artifacts

**r1 (Sol R1 on 167d78b1c).** Code: `exynos9810-max77705-muic.c` and the typec model; see section 6
for the r1 build and artifacts. The r0 numbers below are kept for reference.

Code tree 32d2712a2 (this section is a later doc-only commit), `O=/mnt/ssd/eff2/out`, `make
ARCH=arm64 LLVM=-18`. The config is `crownlte-int13.config`, unchanged (`00f766de...`). The
kernel code changes are `cpuidle-exynos9810.c`, `exynos9810-max77705-muic.c` and
`crownlte-sx9320.c`.

**Build:**
- Full Image from an empty output directory: rc 0, 73 warnings, all in the vendor Wi-Fi driver
  `bcmdhd_101_16`, as int13.
- The final Image after the commits: 0 warnings; a re-make compiles nothing.
- W=1 (forced): 0 warnings, 0 errors on the three changed C files.
- checkpatch: 0 errors, 0 warnings on the diff.
- Sensor-hub guard `crownlte-shub-guard.sh s2 drivers/sensorhub`: rc 0.

**Host tests** (`/mnt/ssd/eff2/tests-e2.sh` = int13's `tests-i13.sh` on this tree): all rc 0, the
int13 numbers, plus the new typec model scenario.

| Test | Result |
|---|---|
| shub-tlf | 84 PASS, 0 failures |
| e9810-eint | 102 checks, 0 failed |
| shub-s3-model | PASS |
| loglimit | PASS, 0 failed |
| rail-outcome | 864 cases, 0 failed |
| e9810-sleep-test | 139 checks, 0 failures |
| display-model-test | 3,078,589 checks, 0 failures |
| panel-brt-test | 198 checks, 0 failures |
| sec-nfc-bl-test | 52,534,941 checks, 0 failures |
| audio-pm-model | PASS (23178 states) + 6 mutations caught |
| A5b r2 / r3 models | 15497 / 34267, 0 stalled |
| gen_mdnie | table data identical (one header comment line differs, as int12/int13) |
| **max77705 typec model** | **13 scenarios (int13: 12, + `path_poll`) + 20,000 storms PASS** (ASan/UBSan); coverage identical to int13 (VBUS on 965,739 ... otg_host 10,305,595) |

**DTBs** (`rom-ram/src/build-dtb.sh`):
- 33 dtc warnings each, as int13.
- The int13 trial and daily DTBs rebuild byte for byte from this tree (`6098aca9...`,
  `fc257bdb...`).
- Flattened diffs against them: exactly `model` and `samsung,s2idle` on
  `/soc@0/cpuidle@14070000` (both DTBs keep big C2 armed: `c2-boot-cpus 0xf0`, 45 s).

| File | sha256 |
|---|---|
| Image (`/mnt/ssd/eff2/ko`) | `96e06a02fb8663744fe605b3a4b3ceb5f5e43fd656861a0b476aa4a45a386c9d` |
| config (`crownlte-int13.config`) | `00f766de91941537471f1a693fab9605bfa29d127ab31663c3aa9d89b1cfed87` |
| DTB trial `exynos9810-crownlte-romram-v23a-eff2` | `6eb9f5c79c0e4cad2df7f46f3c16f190c6b237433559bd2d0fe020585f77ec09` |
| DTB daily `exynos9810-crownlte-eff2` (not packed) | `b247ff67fa13c7ca69f28772ee5124e2ad0dc1efcd263fdbc2772ac00d35de7c` |
| `rom-ram/pack-romram-eff2` recovery.img | `8b872ccca1f0a68bae32cc0ae6fd046b16981b459703d303b47fb3a29b5b9671` |
| manifest.json | `a83864cae6aebd5aa1d9191842f1f7042552fbf05c017eb217fb0e143a4a1c03` |
| loader | `399d0c0fd924e7f3bbe44051e4aa90fe424553fca2a07056cc7cc99dcc728967` |

Pack details: `/mnt/ssd/eff2/pack-eff2.sh`, shim bbea959, ramdisk build-37 `8c6bdaee...`,
parent a8198be0, restore RECOVERY 8763860c, mode 0600, 68149248 bytes. It contains device data:
do not publish. PC copy with `SHA256SUMS` and `PROVENANCE.txt`:
`C:\Users\Patrick\tools\trial-romram-20261104\eff2\`.

**Trial plan:**
1. Run the int13 checklist (integration-13 section 7).
2. Run the sleep tests T1/T1b/T2/T3 (section 8), with the eff-2 notes there:
   - after T1, read the s2idle usage counters (section 1 test plan);
   - s2idle no longer counts toward PID1's 600 s.
3. Check the USB replug: `BC_STATUS` lines and `CONTROL1 <=` within 2 s with the screen on and
   ≤ 6 s with it off.
4. Check that no line `CONTROL1 not applied after` appears.

## 6. r1 build, tests, artifacts (Sol R1 on 167d78b1c)

Code tree eb94f566f: commit 2bb20b781 (driver and typec model) plus a doc-only commit. Config
and DTBs are unchanged: the trial and daily DTBs rebuild byte-identical to r0 (`6eb9f5c7...`,
`b247ff67...`), with the same flattened diff against int13.

**Build:**
- W=1 (forced): 0/0 on `exynos9810-max77705-muic.c`.
- checkpatch: 0/0.
- Image (incremental): 0 warnings; a re-make compiles nothing.
- Sensor-hub guard: rc 0.

**Host tests** (`/mnt/ssd/eff2/tests-e2-r1.sh`): all rc 0 with the numbers of section 5.
- typec model: **14 scenarios** (+ `path_sleep`) + 20,000 storms PASS. Coverage is unchanged.
- `path_poll` now covers the recovery after all five fast attempts failed (exact backoff gaps)
  and a dead MCU over 300 polls.

| File | sha256 |
|---|---|
| Image (`/mnt/ssd/eff2/ko-r1`) | `8ac946ec825accdc9d4b6a8c18100ad6629ade9926645064367ed1f26a3d950d` |
| config | `00f766de...` (unchanged) |
| DTBs | unchanged: trial `6eb9f5c7...`, daily `b247ff67...` |
| `rom-ram/pack-romram-eff2-r1` recovery.img | `2e166d573ef06b1bf2301fb9e7c583f4945d416ec914f430d7ea18df38559242` |
| manifest.json | `26b78b94b6df86764322a2167fea9cd39ce34eee703f9f77d5f78d39a6e393b6` |
| loader | `efc8b0ebf60dbe1db47fb42b93e6a69459fe43c11f8fea52e1bcfdf98b6a1909` |

PC: `trial-romram-20261104\eff2-r1\` (replaces `eff2\`, whose recovery.img is deleted).

**r1 test plan addition:** the T1 s2idle test with the USB cable in; while the phone sleeps,
unplug and replug the cable. After the wake, a `CONTROL1 <=` line follows the resume and adb
comes back (it previously could stay away).

## 7. r2 (Sol R2 on 170e47bea: approved; one nit)

R2-S1: if an apply was in backoff before the sleep and both the BC_STATUS read and the CONTROL1
write fail at the resume poll, the pending resume check inherited the backoff delay (up to 60 s
instead of 2 s). Fix: `muic_owed_ms()` returns `poll_ms` while `resume_check` is pending
(`exynos9810-max77705-muic.c:251`). Once the check resolves with VBUS present, the fast retries
restart.

Test: the typec model's `path_sleep` adds the case. The pre-r2 driver fails it at the 2 s check;
r2 passes. The model invariant uses the same rule.
