# Efficiency 1: idle wakeups on 6.12 vs 4.9 (crownlte-eff-1)

Branch `crownlte-eff-1`, from `crownlte-integration-10` 4bce5d125. Build-only: nothing in
this branch ran on the phone. The goal is idle efficiency at least as good as the vendor 4.9
kernel without losing performance.

## 1. Summary

- **int8, int9 and int10 do not arm C2 at all, in the trial or the daily DTB.** The sensor-hub
  and audio trial DTBs deleted `samsung,c2-boot-cpus` so that feature trials could not touch
  the C2 quarantine record (sensors-s1.md, audio-a3.md R5). int8's daily DTB copied "C2 not
  armed" from its trial DTB, and int9/int10 inherited it. So the best combined build idles all
  eight CPUs in WFI only. On 4.9 the CPUs sit in C2 about 84 % (LITTLE) and 90-92 % (big) of
  the time. eff1 re-arms big C2 (cpu4-7) with the hardware-run int7 settings in both a trial
  DTB and a daily DTB. **This is the largest energy item in this branch.**
- The 6.12 idle numbers we have come from int7, which had big C2. With the screen dark:
  - big CPUs: 62-74 idle exits/s. C2 residency is 83.6-86.0 % against 4.9's 90.3-91.8 %.
    The gap is the share of time in WFI: 7.8-10.0 % on 6.12 against 2.0-3.3 % on 4.9. The
    WFI periods average 2.2 ms, below big C2's 3.5 ms target residency.
  - LITTLE CPUs: 170-249 idle exits/s, all in WFI. 4.9 shows 139-169 exits/s, mostly in C2.
  - The average LITTLE idle period is 3.4-6.9 ms on 6.12, against 7.7-10.7 ms for 4.9's C2.
    Both look tick-paced, at 250 Hz on 6.12 and 100 Hz on 4.9 (section 3.1).
- The `849/s on cpu7` figure (`exynos9810-mct-bc: report`, HZ=250) is **not an idle number**.
  It is a 2 s sample taken at 90 s while Android was still busy: the camera provider was in a
  crash/restart loop, the modem daemons were starting and the sensor hub was running. Only the
  sensor-hub builds show it (S2 r13 849/s, r18 977/s); int7 shows 62/s at the same moment.
  Anything above 250/s is hrtimers beyond the tick. These logs cannot attribute it, which is
  why section 6 adds a measurement self-test.
- Kernel-side periodic wakeups that 4.9 does not have, and that eff1 fixes:

| Source | Before | After |
|---|---|---|
| Mali DVFS metrics hrtimer | 30 ms, from probe, forever | parked after 50 ms of GPU off time, as 4.9's runtime-PM gating (r1) |
| KFENCE | 100 ms (4.9 has no KFENCE) | 500 ms, deferrable |
| Four TMU zones | four unaligned 1 s polls | whole-second rounded, so they can share a wakeup |
| Sensor-hub session watch | 1 s, non-deferrable | deferrable |
| MAX77705 MUIC poll | 2 s | whole-second rounded |

## 2. Data used

| Source | What it gives |
|---|---|
| `trial-romram-20261104\int7\snap-{off,dark}-*.txt` (int7, big C2 armed, LITTLE WFI) | cpuidle usage/time per CPU and state, uptime: screen off 124.5→250.4 s, dark 294.2→388.1 s |
| `c2-runtime-design.md` §3 (4.9.337, screen off, USB powered, 463→523 s) | 4.9 per-CPU WFI/C2 rates and residency |
| `serial-ready.bin` of int6, int6-bench, int7, perf-adb, shub-s2-r13, shub-s2-r18 | `exynos9810-mct-bc: report` per-CPU arch_timer irqs/s over 2 s at 88-90 s |
| `serial-ready.bin` boot logs | cpuidle/C2 detector setup lines, timelines |
| code: 4bce5d125, `/root/crownlte-hid-kernel` + `out/.config` (4.9) | timers, workqueues, configs |

No trial captured `/proc/interrupts`, so this analysis cannot split wakeups by IRQ source.
Sections 6 and 7 fix that for the next trial and for 4.9.

### 2.1 Idle states, 6.12 int7 vs 4.9 (rates per second, residency % of wall time)

| CPU | 6.12 dark: exits/s | WFI % (avg) | C2 % (avg) | 4.9: exits/s | WFI % | C2 % (avg) |
|---|---|---|---|---|---|---|
| cpu0 | 218 | 86.5 (4.0 ms) | — | 169 | 4.8 | 84.3 (7.7 ms) |
| cpu1 | 249 | 89.4 (3.6 ms) | — | 144 | 5.2 | 84.5 (9.7 ms) |
| cpu2 | 189 | 90.0 (4.8 ms) | — | 142 | 6.0 | 84.3 (10.7 ms) |
| cpu3 | 170 | 92.4 (5.4 ms) | — | 141 | 6.0 | 84.3 (10.4 ms) |
| cpu4 | 68 | 7.8 (2.3 ms) | 83.6 (25 ms) | 73 | 3.3 | 90.3 (17.7 ms) |
| cpu5 | 74 | 10.0 (2.2 ms) | 83.7 (29 ms) | 65 | 3.0 | 90.3 (20.6 ms) |
| cpu6 | 67 | 9.2 (2.2 ms) | 85.6 (34 ms) | 58 | 2.7 | 91.5 (22.7 ms) |
| cpu7 | 62 | 8.7 (2.2 ms) | 86.0 (37 ms) | 60 | 2.0 | 91.8 (20.0 ms) |

Screen-off window (int7, 125.9 s) is the same picture: LITTLE 134-264 exits/s, big 70-91
exits/s, big C2 82.1-86.9 %, big WFI 8.6-10.5 %.

Reading it:

- **Total idle time is about the same.** 6.12 big is 91-95 % idle, 4.9 big 93.3-94.2 %.
  6.12 LITTLE is 86.5-92.4 %, 4.9 LITTLE 89.1-90.3 %.
- **The big-core gap is the WFI/C2 split.** 6.12 has about twice as many short (~2.2 ms) idle
  periods on big. Fewer C2 entries happen, but each lasts longer (25-37 ms against 18-23 ms).
  Short periods on a core that is busy 5-9 % of the time point to tick-paced activity: with
  the tick at 4 ms, a core that runs a little work after each tick goes back to idle for the
  rest of the 4 ms. That is under big C2's 3.5 ms target residency, so menu picks WFI. At
  HZ=100 the rest of the tick period is about 8 ms, which is enough for C2. The self-test
  (section 6) measures this directly ("tick-kept" share and wakes by `tick_nohz_handler`).
- **The LITTLE gap is mostly HZ.** 6.12 LITTLE has only WFI (C2 parked), at 1.2-1.7 times
  4.9's exit rate. The average idle periods (3.4-6.9 ms) fit a 4 ms tick that is often kept
  running, the same way 4.9's 7.7-10.7 ms fit its 10 ms tick.

### 2.2 `exynos9810-mct-bc: report` at 90 s (arch_timer irqs/s, HZ=250, 2 s window)

| Build | cpu0 | cpu1 | cpu2 | cpu3 | cpu4 | cpu5 | cpu6 | cpu7 |
|---|---|---|---|---|---|---|---|---|
| int6 (no C2) | 95 | 247 | 152 | 123 | 103 | 98 | 91 | 58 |
| int7 (big C2) | 92 | 142 | 108 | 100 | 85 | 104 | 48 | 62 |
| shub-s2-r13 (no C2) | 225 | 276 | 221 | 175 | 111 | 143 | 169 | **849** |
| shub-s2-r18 (no C2) | 223 | 215 | 199 | 194 | 101 | 194 | 189 | **977** |
| perf-adb (adb busy) | 260 | 326 | 281 | 270 | 223 | 213 | 210 | 206 |

At 80-90 s the ROM-RAM userspace is not idle: `vendor.camera.provider` SIGSEGV/restart loop,
cbd/RIL start, and in the S2 builds the hub session with sensors streaming. The sensor-hub
builds run every CPU at 1.3-3.5 times the int7 rate, and cpu7 runs at 3.4-3.9 times the tick
rate, which means hrtimer-based sleeps (userspace nanosleep or kernel `usleep_range`) pinned
there. The candidates on that path are the lhd daemon's own loops and the SSP/BBD kernel path
(`usleep_range` in `ssp_iio.c`/`ssp_data.c`, the unbound `bcm477x_wq`). 4.9 runs the same lhd.
This is the first thing to read in the eff1 trial's "top wake/hrtimer" list
(`hrtimer_wakeup` = a sleeping task; the per-CPU split names the CPU).

## 3. Where idle wakeups come from on 6.12

### 3.1 Tick and timer infrastructure

| Item | 6.12 (int10) | 4.9 | Effect |
|---|---|---|---|
| HZ | 250 | 100 | tick-paced wakes 2.5x; jiffy timers coarser on 4.9 |
| Tick mode | NO_HZ_IDLE + HIGH_RES | NO_HZ_IDLE + HIGH_RES | same |
| Tick stop in idle | menu decides: kept if predicted idle < TICK_NSEC (4 ms) | stopped at idle entry (tick_nohz_idle_enter, before the governor) | 6.12 keeps the tick through short idles |
| Per-CPU tick device | arch timer (C3STOP); big C2 wakes via MCT-G0 SPI on CPU0 + `IPI_TIMER` broadcast | per-CPU MCT local timers (`mct_tickN`, no broadcast) | every big C2 timer wake on 6.12 also wakes CPU0 |
| Timer migration | 6.9+ tmigr: unpinned timers handled by the last active CPU of the group | unpinned timers go to a busy CPU (`get_nohz_timer_target`) | similar; a big core can be the last active CPU |
| RCU | PREEMPT_RCU, no NOCB/LAZY; a CPU with callbacks keeps its tick (`rcu_needs_cpu`) | PREEMPT_RCU, no FAST_NO_HZ | same mechanism, but 2.5x the tick rate |
| Lockup detectors | softlockup + buddy hardlockup, hrtimer every 4 s per CPU | softlockup + other-CPU hardlockup, same 4 s | same |
| ARM_ARCH_TIMER_EVTSTREAM | off | on | WFE event stream only, no interrupts: no idle effect |
| KFENCE | on, 100 ms work on `system_unbound_wq` | not built | 10 wakeups/s system-wide (eff1: 500 ms, deferrable) |

### 3.2 Periodic work and timers in our own drivers (int10)

"Daily" = also armed by the daily int10 DTB. "Deferrable" = runs only when its CPU is busy anyway.

| Source | Period | Timer | Daily | 4.9 | eff1 |
|---|---|---|---|---|---|
| Mali `dvfs_callback` (kbase metrics) | 30 ms, from probe, forever | hrtimer | yes | 30 ms, stopped at runtime-PM off, 50 ms after the GPU went idle (`gpex_dvfs_start/stop`) | **parked after 50 ms off** (§5.1) |
| TMU zones BIG/LITTLE/G3D/ISP polling | 1 s each, unaligned | `thermal_wq` (per-CPU, global timer) | yes | BIG 1 s polling; LITTLE/G3D/ISP from TMU interrupts | **rounded to whole seconds** (§5.3) |
| cpuidle C2-LOST detector | 2 s on CPU0, highpri; pings big CPUs that have been in C2 > 1 s | normal | yes | none (no S0 chain on 4.9) | kept: S0 safety chain; ≤ 0.5 wake/s per long-idle big core |
| cpuidle `c2 stats` | 10 min | (inside detector) | yes | — | kept |
| ACPM log poll + timestamp (`logging-period 500`) | 500 ms | freezable wq | yes | the same, 500 ms | kept (parity; timestamps need < 0.68 s spacing) |
| sensor hub `s2_watch` (session liveness) | 1 s while a session runs | normal | yes | — | **deferrable** (§5.2) |
| SSP debug timer | 5 s | timer, round_jiffies_up | yes | the same | kept |
| BBD `stat1hz` | 1 s | timer | only if lhd enables stats | the same | kept |
| BBD LK timer | `timeout_sec` | one-shot | yes | the same | kept |
| MAX77705 MUIC poll (`poll_ms`) | 2 s, I2C read | normal | yes | interrupt-driven (MUIC IRQ) | **rounded to whole seconds** (§5.4) |
| MAX77705 battery monitor | 30 s (10 s on cable, `KICK_PERIOD_MS`) | power-efficient wq | yes | sec_battery polling, similar | kept |
| Wi-Fi DHD watchdog | 0 (`CUSTOM_DHD_WATCHDOG_MS=0`) + runtime PM | — | yes | the same Samsung flags | kept |
| Trustonic `sec_os_booster` hrtimer | only while a boost runs | hrtimer | yes | the same | kept |
| decon TE IRQ | 60 Hz while the panel is on | IRQ | yes | 60 Hz | kept (§8 continuous refresh) |
| A5 card registration poll | 500 ms until registered, then slow poll after give-up | freezable | yes | — | kept (stops after registration) |
| devfreq MIF/INT interactive | only after a QoS change (down delay) | on CPU0 | yes | the same (QoS only) | kept |
| cpufreq retry, boot QoS end, bus boot work | one-shot / backoff | normal | yes | — | kept |
| mct-bc report (86 s), cpufreq/perf report, TMU/ACPM/s2mps18/Mali/touch/WDT/BT/ADC self-tests, S2 report, A5 self-test, A2 PM trial, DPU idle snapshots | one-shot | — | **no** (DT opt-ins, absent from the daily DTB) | — | kept behind their DT opt-ins |
| mct-bc local-timer window | 600 s | — | only with `samsung,mct-local-timers` | — | kept |

### 3.3 Interrupt and workqueue placement

- **SPIs.** GICv2 routes an SPI to the first CPU of its affinity mask, so every device IRQ
  goes to CPU0 unless a driver or userspace moves it. In our drivers: mct-bc forces its IRQ
  to CPU0. abox-a2 binds its IRQ to its gate CPU. DHD sets the Wi-Fi IRQ and DPC affinity
  through Samsung's load-balancing code (`DHD_LB*`, `DHD_CONTROL_PCIE_CPUCORE_WIFI_TURNON`),
  as on 4.9. CPU0 is never C2-armed by design (the C2 driver uses it to drive the detector
  and self-tests), so concentrating SPIs there costs only WFI exits. That keeps cpu1-3 (the
  future LITTLE C2 candidates, S1b: cpu1-2) and cpu4-7 (C2) quiet. **No change needed.** The
  self-test prints every busy IRQ with its effective affinity, so a trial shows any IRQ that
  lands elsewhere.
- **Workqueues.** Delayed work queued without a CPU uses a global (unpinned) timer. Since
  6.9 the tmigr hierarchy hands those timers to the last active CPU, which can be a big core.
  `wq_unbound_cpumask` is all CPUs, the same as 4.9. Restricting unbound work to LITTLE
  (`workqueue.unbound_cpus=0-3`) would keep big cores quieter, but it would also move fscrypt
  decryption, dm and f2fs/ext4 post-read work to LITTLE and cost I/O performance. **Not
  done:** it needs the trial's "top work" list first (section 8).

### 3.4 Other subsystems (sensor hub, Wi-Fi, BT, touch, display)

- **Sensor hub:** interrupt-driven RX (host_req EINT, SHUB_INT), plus the 1 s session watch
  (now deferrable), the 5 s SSP debug timer (4.9 parity) and per-transfer `mdelay`/`msleep(1)`
  in `bcm477x_hello` (4.9 code, busy waits rather than timers).
- **Wi-Fi:** DHD with runtime PM, `dhd_watchdog_ms` 0, as 4.9.
- **BT:** host-wake IRQ only, no poller.
- **Touch:** IRQ only, no poller (sec_ts self-test is a DT opt-in).
- **Display:** TE IRQ at 60 Hz while the panel is on. DECON scans out on every TE ("continuous
  refresh", decon_drv.c header), while 4.9 masks the trigger after an update latches. That is
  screen-on MIF and DECON power, not an idle-wakeup source (section 8).

## 4. What 4.9 does differently (policy, not wakeup sources)

| Area | 4.9 | 6.12 int10 (+eff1) |
|---|---|---|
| cpuidle | menu; C2 on all 8 CPUs; LITTLE 70/160/2000 µs, big 235/220/3500 µs (entry/exit/min-residency); CPD on big (10 ms), SICD | menu; **same DT numbers** (`exynos9810.dtsi:140-160`, exit latency = entry + exit in both kernels' `dt_idle_states.c`); C2 off since int8 (eff1: big on); LITTLE C2 parked; no CPD/SICD |
| Scheduler | EMS: energy-aware, capacity LITTLE 299 / big 1024, ontime migration, prefer-perf, FRT | EAS with EM (perf branch: capacity-dmips-mhz 272/785, EM 11 states per cluster, "EAS preconditions … yes"), uclamp |
| schedutil | freqvar: up/down rate limit 5 ms, upscale ratio 5 | `rate_limit_us` 5000 (perf branch, both policies) |
| Input boost | in-kernel input booster (big ≥ 1066, LITTLE ≥ 832 MHz, MIF/INT, stune) | `crownlte-input-booster` (perf branch) |
| Hotplug | bigTurbo governor (2314 MHz with ≤ 2 big cores) | none; big capped at 1794 |
| MIF/INT devfreq | simple-interactive, QoS-driven, boot 40 s at max | `governor_exynos9810_interactive`, QoS-only, same freq_info and boot lock |
| Thermal | BIG power_allocator (ECT PID), LITTLE ladder from ECT, G3D/ISP IRQ trips | BIG power_allocator with ECT PID (perf branch), every zone polled at 1 s |
| HZ | 100 | 250 |

## 5. Changes in eff1 and expected effect

All are build-only. None changes a voltage or frequency table, PMIC or ACPM traffic.

### 5.1 Mali: metrics timer parked while the GPU stays off (r1: Sol R1-S1)

`drivers/gpu/arm/exynos9810/mali_exynos9810_dvfs.c`.

The problem: kbase starts the utilisation hrtimer (`pm.dvfs_period`, 30 ms from DT,
`XG_DEFAULT_PERIOD_MS`) in `kbasep_pm_metrics_init()`. Only the GPU2017-1336 slow-down
workaround ever stops it, and that workaround is not compiled in
(`MALI_HW_ERRATA_1485982_NOT_AFFECTED=y`). So the timer fired 33 times a second for the whole
boot, even with the GPU powered off.

What 4.9 does: kbase's power-off callback only calls `pm_runtime_put_autosuspend()`
(`gpex_pm_power_autosuspend()`, DT `gpu_runtime_pm_delay_time = 50` ms). The 30 ms DVFS work
is cancelled by `gpex_dvfs_stop()` in the runtime-PM off callback, i.e. only after the GPU has
been idle for 50 ms. The next power-on restarts it with `gpex_dvfs_start()`. GPU bursts closer
than 50 ms therefore keep 4.9 sampling, and the gaps between them count as idle. The partial
window at the stop is cancelled and lost.

The fix (r1):
- The power callbacks never stop the timer.
- A timer sample taken after the GPU has been logically off for `XG_METRICS_PARK_MS` (50 ms,
  the 4.9 delay) parks it with `kbase_pm_metrics_stop()`. That is kbase's own atomic-safe state
  machine: the next expiry ends the timer, and a start before then keeps it running.
- The parking sample has already delivered everything up to its expiry to the governor,
  including the last burst, so no powered activity goes unsampled. 4.9 dropped its partial
  window.
- The next power-on moves `dvfs_last` past the time since the parking sample (under
  `metrics.lock`, into a local diff). The GPU was off throughout that time, so no busy time is
  dropped.
- It then restarts the timer for a full period with the new kbase helper
  `kbase_pm_metrics_restart()`: `hrtimer_cancel()` (waits for a running callback, drops a
  queued final expiry), state OFF, then start (r2, Sol R2-S1).
  - A plain start would keep a final expiry that was still queued. For example: parked at
    60 ms, powered on at 89.9 ms, then an almost empty sample at 90 ms. That sample would count
    toward a down step. 4.9's `gpex_dvfs_start()` likewise queues a fresh polling period.
  - The restart runs in the kbase power-on callback: process context, `pm.lock` held, outside
    `g->lock`, because a running callback may be waiting for `g->lock`.
  - Power callbacks are serialised by `pm.lock` and `gpu_on` is already set, so no sample can
    park the timer again meanwhile.
- Bursts closer than 50 ms are sampled continuously, as on 4.9.
- The r0 design stopped the timer at each logical power-off and dropped the gap at each
  power-on. With bursts shorter than one period, no sample was ever delivered (Sol R1-S1).
- State `metrics_parked` and `off_jiffies` live under `g->lock`. Parking takes only `g->lock`
  (plus kbase's atomic stop). Unparking takes `g->lock` to clear the flag, then works on
  `metrics.lock` and the timer without it, so the two locks are never nested.
- Skipped before `kbasep_pm_metrics_init()` and after `_term()` (`initialized`), and while the
  slow-down workaround owns start/stop.
- `gpu_busy` (sysfs) reads 0 while parked. The idle frequency drop (`xg_idle_work_fn`,
  100 ms after power-off) is unchanged.

Expected: about −33 wakeups/s on one CPU whenever the GPU has been idle for more than 50-80 ms
(screen off, or a static screen once kbase powers the GPU down).

### 5.2 Sensor hub: deferrable session watch

`crownlte_shub_s2.c`, `s2_watch` becomes `DECLARE_DEFERRABLE_WORK`. Every open still checks
`s2_session_dead()` synchronously (`shub_sess_decide`), so a new lhd never waits on the watch.
A dead session holding the hub keeps the hub stack busy, so the deferrable timer runs soon in
that case anyway.

Expected: −1 wakeup/s whenever lhd runs.

### 5.3 Thermal core: whole-second rounding for 1 s polls

`thermal_core.c`: `delay >= HZ` instead of `> HZ` before `round_jiffies_relative()`.

The four TMU zones poll at exactly 1000 ms, so upstream never rounds them, and they fire at
four unrelated offsets. Rounded, the zones that poll from the same CPU expire in the same
jiffy. Passive polling (50/100/250 ms) is unchanged. `round_jiffies` moves an expiry by at
most a quarter second early or up to the next second, so the zones are still sampled about
once a second.

Expected: up to 4 → 1 wakeup/s.

### 5.4 MAX77705 MUIC poll: whole-second rounding, one parameter read

The 2 s BC_STATUS poll (it re-applies the USB switch after VBUS returns) is rounded to whole
seconds. It stays a normal timer: a USB plug-in must not wait for unrelated activity.
`poll_ms` is runtime-writable, so it is now read once per arming (`<= 0` stops the poll).

Expected: shares a wakeup with other rounded pollers on its CPU. The real fix is the MUIC
interrupt (section 8).

### 5.5 Config (`arch/arm64/configs/crownlte-eff1.config`, = int10 + 4 lines)

| Option | int10 | eff1 | Why |
|---|---|---|---|
| `KFENCE_SAMPLE_INTERVAL` | 100 | 500 | Android GKI value. 4.9 has no KFENCE. The memory-safety sampling stays on. |
| `KFENCE_DEFERRABLE` | n | y | The sampling timer runs only on a busy CPU (Kconfig help: "avoids forcing CPU wake-ups if the system is idle"). |
| `CPU_IDLE_GOV_TEO` | n | y | Built in for the A/B in the self-test. menu stays the default (rating 20 against teo's 19), as on 4.9. |
| `CROWNLTE_IDLE_STATS` | — | y | The measurement self-test. It is inert without its DT node. |

Expected: KFENCE drops from 10 wakeups/s to roughly none on an idle phone.

Not changed: HZ stays at 250. HZ=100 would match 4.9 and probably recovers part of the big
C2 share and most of the extra LITTLE exits. But it changes jiffy granularity for every driver
that was hardware-verified at 250, and it slows schedutil ramp-up for a single long-running
task (one PELT/tick update per 10 ms instead of 4 ms). Decide it from the self-test's
"tick-kept" and `tick_nohz_handler` numbers (section 8). It needs a full rebuild and an A/B
pack (`eff1-hz100`).

### 5.6 DTBs

- `exynos9810-crownlte-romram-v23a-eff1.dts` (trial) = int10 trial DTB plus:
  - `samsung,c2-boot-cpus = <0xf0>` and `samsung,c2-arm-delay-ms = <45000>` (int7);
  - the `crownlte-idle-stats` node: four 60 s windows from 180 s, 30 s apart (180-240,
    270-330, 360-420, 450-510 s: after the int10 self-tests, done before ROM-RAM PID1
    restarts at 600 s), governors menu, teo, menu, teo.
  - No trial token: the quarantine record is clear (floor 0xc2c20005 since int7), and a C2
    loss during this trial quarantines C2 for later boots, as in int7.
  - Flattened diff against int10's 89981283 (which this tree rebuilds byte for byte): exactly
    `model`, the new node and the two cpuidle properties.
- `exynos9810-crownlte-eff1.dts` (daily) = int10 daily DTB (134f46d4, also rebuilt byte for
  byte) plus the same two cpuidle properties.
  - Diff: exactly `model` and those two properties.
  - Not packed: run the eff1 trial first.

Expected from big C2: big cores go from about 91-95 % WFI (int6/int10 idle) to int7's
83.6-86.9 % C2 plus 7.8-10.5 % WFI.

## 6. Measurement self-test (`drivers/cpuidle/crownlte-idle-stats.c`)

DT opt-in only (`compatible = "samsung,crownlte-idle-stats"`). Without the node nothing is
registered.

During a window it registers probes on these tracepoints: `power:cpu_idle`,
`irq:irq_handler_entry/exit`, `ipi:ipi_entry`, `timer:hrtimer_expire_entry`,
`timer:timer_expire_entry` and `workqueue:workqueue_execute_start`. Per CPU, with local
interrupts off, it counts:

- **wakes**: idle exits. Each is attributed to the first interrupt handled after the exit.
  That covers the arch-timer PPI and the IPIs, which `handle_percpu_devid_irq` traces too. The
  attribution is refined by the IPI reason (for example "Timer broadcast interrupts") and by
  the first hrtimer that expires inside that interrupt (for example `tick_nohz_handler`,
  `hrtimer_wakeup`). "none" = an exit with no interrupt before the next idle entry.
- **entries** and **tick-kept %**: idle entries and how many still had the tick running
  (`tick_nohz_tick_stopped()` at entry, after the governor's decision), per state;
- every interrupt per CPU (by IRQ number, name and effective affinity) and every IPI reason;
- every hrtimer, timer_list and work function (top 12 by wakes or by count, with per-CPU
  rates);
- cpuidle `usage/time/above/below/rejected` deltas per state: per-state rates, residency,
  average period. `below` means the governor chose too shallow a state, which is the counter
  that explains the big-core WFI share.

Windows:

- DT: `samsung,idle-stats-start-ms` (default 180000), `-window-ms` (60000, 5-600 s),
  `-gap-ms` (60000; the eff1 trial DTB uses 30000), `-windows` (≤ 8), `-governors`
  (optional, one per window).
- The driver switches to a window's governor (`cpuidle_switch_governor()`, under
  `cpuidle_lock`, the sysfs path) before the window and back to the boot governor after it.
- Manual windows: `echo 60 > /sys/devices/platform/crownlte-idle-stats/run` (root). The
  last report is in `.../report` (root, binary attribute, the full text).

Output: kmsg lines prefixed `idle-stats:`. The format, with made-up values:

```
idle-stats: window 1: 60002 ms, governor menu, HZ 250, uptime 240 s, scheduled (DT)
idle-stats: cpu4: idle 93.1% wakes 64.2/s (timer 40.1 ipi 20.3 dev 3.0 none 0.8) entries 3852 tick-kept 41%
idle-stats: cpu4 states: [WFI 38.0/s res 8.1% avg 2130 us above 0 below 1501 rej 0 tick-kept 60%] [c2 26.2/s res 85.0% avg 32400 us ...]
idle-stats: cluster1 (4 cpus): idle 93.4% wakes 66.0/s per cpu, residency: state0 8.5% state1 84.9%
idle-stats: cpu4 irqs: [IPI Rescheduling interrupts 12.0 w9.0] [IPI Timer broadcast interrupts 25.0 w25.0] ...
idle-stats: cpu4 devirqs: [11:arch_timer 30.0 w15.1 aff 4] ...
idle-stats: top wake/hrtimer: tick_nohz_handler 812.3/s wakes 402.0/s | c0=210.0 c1=...
idle-stats: top timer_list: ... / top work: ...
idle-stats: end window 1 (table drops 0)
```

Cost:
- Probes only run inside windows. Each probe is a handful of per-CPU counter updates with
  local interrupts off.
- About 6.5 KB per CPU of tables plus two `nr_irqs` arrays, allocated per window.
- One work item at each end of a window.
- The governor A/B briefly sends every CPU through `default_idle_call` while it switches,
  which is the upstream sysfs path.

How to read a trial:
1. The `cluster1 ... residency` line should show big C2 near int7 (≥ 83 %).
2. In "wakes (timer/ipi/dev)" on cpu4-7, `IPI Timer broadcast` wakes are big C2 timer wakes;
   each one costs a CPU0 MCT interrupt too.
3. Read the "tick-kept %" and `tick_nohz_handler` wakes on LITTLE. If the tick is kept on most
   entries, HZ is the LITTLE lever.
4. Compare `below` on big WFI between menu and teo windows.
5. `top wake/hrtimer` names any poller left. `hrtimer_wakeup` on one CPU means a sleeping
   task: look it up in the same window with `top work`.

## 7. The same numbers on 4.9 (unrooted, over adb)

`tools/testing/crownlte/idle-snapshot.sh` (PC side, read-only, nothing written on the
phone) captures `/proc/uptime`, every `cpuN/cpuidle/stateK` name/usage/time/above/below, the
current cpufreq of each policy and `/proc/interrupts`.
`tools/testing/crownlte/idle-compare.py a b` prints per CPU:

- `cpuN: idle P% entries E/s | [state R/s res P% avg U us]` (the self-test's `cpuN:` and
  `cpuN states:` lines; "entries" = idle exits = the self-test's "wakes");
- `cpuN irqs/s: total T timer A ipi I dev D | top rows`. Timer means `mct_tickN` on 4.9, and
  `arch_timer` plus the `Timer broadcast` IPI on 6.12.

Procedure:
1. Connect USB, set the screen timeout short and let the screen go off. On Git Bash first run
   `export MSYS_NO_PATHCONV=1`.
2. Run `idle-snapshot.sh a.txt`, wait 60 s with the phone untouched, then run
   `idle-snapshot.sh b.txt`. Repeat a few times.
3. Run `python3 idle-compare.py a.txt b.txt`.
4. Run the same on a 6.12 ROM-RAM boot with ADB=1 (romram-adb.ps1) for an apples-to-apples
   pair, alongside the self-test windows.

On both kernels the USB connection itself keeps the dwc3 controller active and adds adb
traffic, so compare like with like (both on USB). 4.9's per-cause wake attribution (which
interrupt ended an idle period) needs root and ftrace, so 4.9 is compared at the
interrupt-rate level.

## 8. What is left

- **LITTLE C2: still parked, not armed in any eff1 DTB.** Arming it lost cores on hardware
  (EL3/APM per-core state race suspected, c2-runtime-design.md §2.4, little-c2-apm-re.md).
  LITTLE runs WFI at about 87-92 % of wall time, where 4.9 has C2 84 %. This remains the
  largest gap after big C2, and it is out of scope here.
- HZ=100 A/B (`eff1-hz100` pack): decide from the trial's tick-kept % and
  `tick_nohz_handler` wakes on LITTLE and the big WFI `below` counts.
- MCT local timers for big C2 cores (4.9 parity, no CPU0 broadcast wake and no IPI): the code
  exists (`samsung,mct-local-timers`, LITTLE-only takeover today). It needs a trial.
- DECON trigger masking after an update latches (4.9 behaviour): saves MIF/DECON fetch at 60
  Hz on a static screen. A display-driver change that needs a hardware test.
- MAX77705 MUIC interrupt instead of the 2 s poll. TMU interrupts for LITTLE/G3D/ISP (4.9:
  polling 0).
- CPD (big cluster power-down) and SICD: not ported (tuning-inventory 4.3).
- Unbound workqueue cpumask / RCU NOCB+LAZY: candidates only if the trial's "top work" or
  RCU-kept ticks show them. Both change performance or behaviour, so not blind.
- The cpuidle C2 detector's 2 s scan and its pings of long-idle big cores: kept (S0 safety
  chain). Revisit only if the trial shows them among the top wake sources.

## 9. Risks

- **Big C2 armed again.** It ran on hardware in int6-c2-r2 and int7, but never together with
  int8-int10's audio (A2/A5 service, gate CPU, IPI-armed bounds), sensor hub S2/S3 or the
  audio PM trial. A loss triggers the S0 chain (detector, WDT stop-petting, reboot, quarantine
  record) as in int7. Watch for `C2-LOST`, `deep idle disabled` and RCU stalls in the trial.
- **Mali timer gating.** A missed restart would leave DVFS frozen at the idle level while the
  GPU renders. The restart sits in `xg_dvfs_power_on`, which both power paths (`xg_power_on`,
  `xg_pd_power_on`) call. Parking happens only at a sample with the GPU off for at least 50 ms.
  Check `gpu_busy` and `gpu_clock` while scrolling/animating in the trial.
- **Governor A/B** uses the upstream switch path; cpuidle sysfs directories are removed and
  re-added during a switch, so a concurrent `snap` read can fail once.
- **Rounded thermal polls** move a sample by up to about 0.25 s early or late. The passive
  (throttling) polling is exact.
- **KFENCE at 500 ms, deferrable**: fewer sampled allocations, as in GKI.

## 10. Build and artifacts

See the commit log of `crownlte-eff-1` and `PROVENANCE.txt` in the pack directory for the
hashes of Image, DTBs, config, ramdisk and recovery image.
