# crownlte integration 11: gpu-pm-1 (int10 + eff-1 + GPU PM) + sleep-1 + hw-1

Branch `crownlte-integration-11` from `crownlte-gpu-pm-1` c0249928c (= int10 4bce5d125 +
`crownlte-eff-1` + `crownlte-gpu-pm-1`, both Sol-approved). Build only; this combination has
not run on the phone. It is the first build in which a real system sleep can be tested:
gpu-pm-1 removed the Mali veto (sleep-1 G12), sleep-1 brings the UFS fix (gpu-pm-1 veto audit
#2), the suspend ops and a wake key.

| Branch | Tip merged | State | Doc |
|---|---|---|---|
| `crownlte-gpu-pm-1` | c0249928c (base) | Sol-approved | `efficiency-1.md`, `gpu-pm-1.md` |
| `crownlte-sleep-1` | c62845115 | Sol-approved; never run | `sleep-1.md` |
| `crownlte-hw-1` | 0227548c3 | Sol-approved; never run | `hardware-survey.md` |

Both merged branches are based on int10 4bce5d125, as is gpu-pm-1.

Commits:

```
14ade6c7b Merge crownlte-sleep-1 (c62845115) into crownlte-integration-11
313f68a51 Merge crownlte-hw-1 (0227548c3) into crownlte-integration-11
b4e121303 crownlte: one timed trial at a time (integration-11)
2e361ea05 arm64: dts/configs: crownlte integration-11 daily, trial and -rtc DTBs, int11 config
506b85590 Documentation: crownlte integration-11
1af72470e arm64: dts: crownlte int11 trial: the A2 no-deadline gate for the sleep tests   (r1, section 12)
516660fe8 Documentation: crownlte integration-11 r1 (A2 no-deadline gate, deadline audit)
(this doc update: r2, section 13)
```

**r1** (Sol R1 on 506b85590: CHANGES, one blocker): the trial DTBs (trial and -rtc) use the A2
no-deadline gate instead of the inherited 700 s A2 watchdog deadline, which refused every s2idle
and would have run out during a deep sleep. Section 12 has the change and the audit of every
watchdog, deadline and timer in the trial DTBs.

**r2** (Sol R2 on 516660fe8, doc only): s2idle does not stop the clocks on this port (no
`enter_s2idle`), so s2idle time counts toward the PID1 deadline and jiffies run through it. The
timeline (3.1), the per-test time budget (section 8), the audit (section 12) and the risks are
corrected; section 13 has the details.

## 1. Conflicts and resolutions

Files changed by more than one side (merge base int10 4bce5d125 for all three):

| File | Sides | Resolution |
|---|---|---|
| `drivers/soc/samsung/exynos9810-max77705-muic.c` (textual conflict, probe) | eff-1: the poll is armed through `muic_poll_arm()` (one read of the runtime-writable `poll_ms`, whole-second polls with `round_jiffies_relative()`); sleep-1: the instance is published under `s9p_muic_global_lock` for the arbiter's `exynos9810_max77705_bc_status()` | both: `muic_poll_arm(m)`, then the publish; sleep-1's remove clears the pointer under the lock before `cancel_delayed_work_sync()` (unchanged). The arbiter read and the poll use the same `muic_read()` (I2C, process context) as sleep-1 had them |
| `drivers/soc/samsung/Kconfig`, `Makefile` | sleep-1 `EXYNOS9810_SLEEP`; hw-1 `CROWNLTE_HALL_SYSFS`, `CROWNLTE_MAX77705_PMIC` | auto-merged, both kept |
| **DT: gpio-keys** (semantic: `exynos9810-crownlte-sleep1.dtsi` and `exynos9810-crownlte-hw1-input.dtsi` each define the 4.9 gpio_keys node, as `/gpio-keys` and `/gpio_keys`) | the same four keys (KEY_POWER gpa2-4, KEY_WINK/Bixby 703 gpa0-6, VOLUMEDOWN gpa0-4, VOLUMEUP gpa0-3), the same pin settings (power: function 0xf only; volume/Bixby: function 0xf, pud 0, drv 0), active low, **wakeup on power and Bixby** in both, the volume keys not, all as 4.9 (`exynos9810-crownlte_eur_open_26.dts:12978-13010`). hw-1 also sets `label = "gpio_keys"` (the input device name the vendor keylayout and `crownlte-hall-sysfs` look up) | one node: hw-1's `gpio_keys` (the union of the correct properties: everything sleep-1's node has, plus the input name). sleep-1's node and its three pin groups are deleted in `exynos9810-crownlte-int11.dtsi` (two nodes would request the same GPIOs; the second probe would fail). sleep-1's arbiter needs only the power key's EINT wake bit (`samsung,required-eint-wake-bits` 0x60c bit 20), which hw-1's wakeup-source power key arms through the same S3 EINT wake mask. Hall (gpa3-6) and certify hall (gpa0-2) stay wake sources, as 4.9 |

Expected but not conflicting: `pinctrl-exynos.c`, `s3c2410_wdt.c` and `ufshcd.c`/`ufs-exynos9810.c`
are changed by sleep-1 only (S3's EINT code is already in the int10 base); the DT includes and the
config fragments are combined in the new integration files (sections 3 and 5), not in the
branches' files. Every guard of every side is unchanged: int10's (A2/A3/A5 bounds, LDO34/LDO37
outcome and backoff, SysMMU containment, audio quarantine), eff-1's (C2 record/quarantine, Mali
metrics parking), gpu-pm-1's (register fence, owed reset, bounded domain retries), sleep-1's
(arbiter vetoes and backoff, display gate, UFS guard passing only the system-PM POWERDOWN SSU,
USB rule, TMU AP_RESUME latch, deep-only watchdog keep-armed, S-RTC write policy) and hw-1's
(G-HAPTIC/G-LED closed, USI read-backs).

## 2. Integration code (b4e121303): one timed trial at a time

The trial DTB runs three timed trials: the audio PM trial (int10, earliest 130 s), the GPU PM
trial (gpu-pm-1, 160 s) and the idle-stats windows (eff-1, 180-510 s). Their DT times are
earliest starts. Realistic durations are short (audio ~2-6 s, GPU < 1 s), but the audio trial's
own bounds allow up to ~265 s (service by 175 s at worst, cycle steps 3 x 5 s, resume boot 35 s,
readiness 40 s), so times alone cannot keep them apart. New:
`include/soc/samsung/crownlte-trial.h` / `drivers/soc/samsung/crownlte-trial.c` (built in): one
token, claimed by address under a spinlock, process context, no other effect.

| Trial | Claims | While another holds it | Releases |
|---|---|---|---|
| audio PM (`exynos9810-abox-a2.c`, `a2_pm_test_fn()`) | before the cycle, once the service runs | re-arms its delayed work every 1 s (freezable, short invocations) | wherever it ends: PASS/FAIL/SKIP/INVALID (`a2_pm_test_end()`) |
| GPU PM (`mali_exynos9810_pm.c`, `xg_pmt_work()`) | first thing in its work item | re-arms in 2 s | after its result line |
| idle-stats (`crownlte-idle-stats.c`) | each window, in `is_window_begin()` | a DT window re-arms in 2 s without advancing; a manual window (`.../run`) gets `-EAGAIN` | at the window's end, or if it fails to start |

The first wait of each logs `... waits for the <holder> trial to end`. A wait shifts the later
windows; with realistic durations nothing waits. Gaps between idle windows hold no token. The
token does not involve a real system suspend: the audio trial already reports INVALID when a real
suspend commits in its cycle (int10 r4), the GPU trial is one freezable item (< 1 s), and a real
suspend during an idle window is the owner's choice (section 8 runs the sleep tests after the
windows). No daily DT has any of these trials.

## 3. DT

New: `exynos9810-crownlte-int11.dtsi` (sleep-1 opt-ins via `sleep1.dtsi`, hw-1 input/max77705/
spen/grip dtsi, one gpio-keys node), the daily `exynos9810-crownlte-int11.dts`, the trial
`exynos9810-crownlte-romram-v23a-int11.dts` and `exynos9810-crownlte-romram-v23a-int11-rtc.dts`.

| | Daily `int11` | Trial `romram-v23a-int11` | Trial `-int11-rtc` |
|---|---|---|---|
| base | gpupm1 daily (= eff1 daily = int10 daily + big C2) | gpupm1 trial (int10 trial + big C2 + idle-stats + GPU PM trial) | the int11 trial |
| big C2 (cpu4-7) from 45 s | yes | yes | yes |
| GPU system suspend (no DT change) | yes | yes | yes |
| sleep-1: sleep node, mem_sleep default s2idle, deep only through the arbiter | yes | yes | yes |
| UFS spm_lvl 5 + guard passes the POWERDOWN SSU (`crownlte,deep-sleep-link-off`) | yes | yes | yes |
| DECON-F stop on deep, TMU AP_SUSPEND, watchdog kept armed in deep, `arm,no-tick-in-suspend` | yes | yes | yes |
| display retention trial (`samsung,deep-display-retention-trial`) | **no**: deep vetoed while the display is not proven off | yes (T2) | yes |
| keys (power/Bixby wake), hall, certify hall | yes | yes | yes |
| S Pen W9018, SX9320 grip | yes | yes | yes |
| MAX77705 haptic/LED | gates closed (reads only) | closed | closed |
| PMIC IRQ + RTC wake alarm (S-RTC) | no | no | **yes** (OWNER GATE S-RTC) |
| audio/sensors | int10 daily (A2 boots 25 s + A3 check 20 s as card prerequisites, no A5 self-test, no-deadline gate) | int10 trial self-tests, **r1: no-deadline A2 gate** (no 700 s deadline; every pd-aud access bounded) | as trial |
| self-tests / trials | none | int10's, audio PM 130 s, GPU PM 160 s, idle-stats 180-510 s | as trial |
| bootargs | `panic=30 ro sched_verbose` | `+ no_console_suspend` | as trial |

Checked on the flattened DTBs with a phandle-aware diff (`/mnt/ssd/int11/i11check.py`):
- daily int11 - gpupm1 daily = (sleep1 trial - int10 trial) + (hw1 daily - int10 daily) - the 27
  properties of sleep-1's gpio-keys node and pin groups - the retention-trial property and
  bootargs: 284 properties, 0 other differences;
- trial int11 - gpupm1 trial = (sleep1 trial - int10 trial) + (hw1 trial - int10 trial) - the
  same 27, r1: - `/abox-a2/samsung,abox-a2-deadline-ms`: 287 properties, 0 other differences
  (the -rtc DTB has no deadline property either);
- int11-rtc - int11 trial = sleep1-rtc - sleep1 trial: 9 properties, 0 differences.
- The daily DTB has no trial property: only `samsung,abox-a2-selftest-ms` (25 s, the A2 boots the
  A5 service needs) and `samsung,audio-a3-selftest-ms` (20 s, the card's codec check), as int10
  daily. gpio-keys-compatible nodes: `gpio_keys`, `hall`, `certify_hall`.
- Every DTB: 36 dtc warnings, the int7-int10 set. The int10, gpupm1, sleep1(-rtc) and hw1 DTBs
  rebuilt from this tree are byte-identical to the branches' own (int10 134f46d4/89981283,
  gpupm1 097a1350/8a110f66).

Not built into a pack: the hw-1 gates-open compile check (`romram-v23a-hw1-gates-open`) still
builds from its own file.

### 3.1 Trial timeline (trial DTB)

| Time | Event | Kind |
|---|---|---|
| ~2-5 s | madera probe | |
| 20 s | A3 codec check | self-test |
| 25 s | A2 boots, service ~40 s | self-test |
| 40 s | BT self-test | report |
| 45 s | big C2 armed | |
| 60-109 s | perf, MCT, int7 self-tests | reports |
| 90 s | A5 self-test | report (reads) |
| 130 s | **audio PM trial** (~2-6 s) | trial, token |
| 150 s | shub report | report (reads) |
| 160 s | **GPU PM trial** (< 1 s) | trial, token |
| 180-240, 270-330, 360-420, 450-510 s | **idle-stats windows** (menu, teo, menu, teo) | trial, token |
| > 510 s | one sleep test per boot, within its budget (section 8) | owner |
| 600 s CLOCK_MONOTONIC | ROM-RAM PID1 restart. r2: **s2idle time counts** (timekeeping runs through s2idle on this port); deep sleep (SYS_SLEEP) time does not | |

r1: no A2 deadline any more (the int10 trial's 700 s end-of-boot reset); the PID1 restart ends
the trial boot. PID1's clock is CLOCK_MONOTONIC: `grep -m1 "now at" /proc/timer_list` (ns, root);
in a boot without a deep sleep `/proc/uptime` shows the same value.

## 4. Config: `arch/arm64/configs/crownlte-int11.config`

`crownlte-eff1.config` (gpu-pm-1 has no config of its own) + the sleep-1 and hw-1 symbols, then
olddefconfig. Its delta over `crownlte-int10.config` is exactly the union of the three branch
deltas (checked with sort/diff):

```
eff-1:   +CONFIG_CPU_IDLE_GOV_TEO=y +CONFIG_CROWNLTE_IDLE_STATS=y
         CONFIG_KFENCE_SAMPLE_INTERVAL 100 -> 500, +CONFIG_KFENCE_DEFERRABLE=y
sleep-1: +CONFIG_EXYNOS9810_SLEEP=y
hw-1:    +CONFIG_INPUT_TABLET=y +CONFIG_TABLET_CROWNLTE_W9018=y +CONFIG_INPUT_CROWNLTE_SX9320=y
         +CONFIG_CROWNLTE_HALL_SYSFS=y +CONFIG_CROWNLTE_MAX77705_PMIC=y +CONFIG_PWM=y
         +CONFIG_PWM_SAMSUNG=y (+ the "is not set" lines Kconfig adds for the new menus:
         tablet USB/serial drivers, PWM beeper/vibra/regulator/backlight/clk, other PWM drivers)
```

## 5. Build and tests

- **Full Image** (fresh `/mnt/ssd/int11/out`, `crownlte-int11.config`, tree 2e361ea05): 73
  warnings, all in `bcmdhd_101_16` (the int7-int10 set, int10 also 73), 0 errors;
  `GUARD drivers/sensorhub (s2)` ran. After W=1 the normal rebuild has 0 warnings and a further
  `make Image` compiles nothing.
- **W=1** (forced recompile) on every C file int11 changes relative to gpu-pm-1 and every
  includer of `crownlte-trial.h`: `crownlte-idle-stats.c`, `crownlte-sx9320.c`,
  `crownlte_w9018.c`, `s2mps18-acpm.c`, `pinctrl-exynos.c`, `pwm-samsung.c`,
  `rtc-s2mps18-acpm.c`, `acpm_mfd.c`, `crownlte-hall-sysfs.c`, `crownlte-max77705-pmic.c`,
  `crownlte-trial.c`, `exynos9810-abox-a2.c`, `exynos9810-max77705-muic.c`,
  `exynos9810-sleep.c`, `exynos9810_acpm_tmu.c`, `ufshcd.c`, `ufs-exynos9810.c`,
  `decon_drv.c`, `s3c2410_wdt.c`, `kernel/power/suspend.c`: 0 warnings, 0 errors.
  `mali_exynos9810_pm.c` only builds inside the bv_r38p1 kbase Kbuild (its include paths):
  `make -k W=1 drivers/gpu/arm/bv_r38p1/` recompiles all six `exynos9810/mali_exynos9810_*.c`
  with 0 warnings/errors (the vendor kbase files keep their known W=1 errors, as in gpu-pm-1).
- `scripts/crownlte-shub-guard.sh s2 drivers/sensorhub`: rc 0.
- **Host tests and models of every branch**, all exit 0:

| Test | Branch | Result |
|---|---|---|
| `shub-tlf-test.sh` | S2 + int8 | 84 PASS, 0 failures |
| `e9810-eint-test.sh` | S3 | 102 checks, 0 failed |
| `shub-s3-model.sh` | S3 | PASS (S3 6 interleavings 0 bad; 4.9/S2 18 of 38 bad, as required) |
| `loglimit-test.sh` | int8 | PASS (0 failed, 14 summaries) |
| `rail-outcome-test.sh` | int8 | PASS (864 cases) |
| `e9810-sleep-test.sh` | sleep-1 | 102 checks, 0 failures |
| `audio-pm-model.py` + 6 mutations | int10 r1-r2 | PASS (23178 states, 222 final); every mutation caught |
| `/mnt/ssd/a5b/r2_model.py`, `r3_model.py` | A5b | 15497 / 34267, 0 bad |

  hw-1 and gpu-pm-1/eff-1 have no host tests (eff-1's `idle-snapshot.sh`/`idle-compare.py` are
  phone-side measurement tools); there are no SX9320/W9018 tests.

## 6. Artifacts

| File | sha256 |
|---|---|
| `/mnt/ssd/int11/ko/arch/arm64/boot/Image` (tree 2e361ea05) | 915ae403c030ffa72561525435083b5d96c3e9143932c3552a93deae37ceae01 |
| `exynos9810-crownlte-romram-v23a-int11.dtb` (trial, packed) | 89dbee7e2d6aece4a86f9b2a5d0595b12efdeaf73a231b95e25db52f070aa8b1 |
| `exynos9810-crownlte-romram-v23a-int11-rtc.dtb` (trial S-RTC, packed) | 55f08899453889da4b4b1985c062aaa9776cd9f6c77cce6cc76decbd70d5d7b4 |
| `exynos9810-crownlte-int11.dtb` (daily, not packed) | c5eda8cf37d6e014f23c230f3bb98c478eb57639fd26f75d29a1321c0927cf5d |
| `arch/arm64/configs/crownlte-int11.config` | 1b89933bd00e4f40046a634c6742797e63cc52b13c153d34c189bddbec0f63b6 |
| `rom-ram/pack-romram-int11/recovery.img` (68149248 bytes, 0600; loader 9aa52ab5) | a990e2d854658027f57a675a1057d1ec9a80055c1e8bb38bc88c07614097e5b4 |
| `rom-ram/pack-romram-int11/manifest.json` (0600) | 02422002a3123be3ec4498ba77fd6fe571b8c54d3d54f5dc3246e8be8eaa58a8 |
| `rom-ram/pack-romram-int11-rtc/recovery.img` (68149248 bytes, 0600; loader b22f8334) | 6d9ada331e7a200d84cd3ec6e75f0306f4d3e3e0339b50f5842e50a8feac0712 |
| `rom-ram/pack-romram-int11-rtc/manifest.json` (0600) | c1b6ba6cc3166783aa0879b7e1211098a07b456ee8d4fccd52d1b250b283d328 |

Pack: `/mnt/ssd/int11/pack-i11.sh` runs `rom-ram/src/pack-rom-ram.py` twice with
`KO=/mnt/ssd/int11/ko`, shim bbea9590b, **ramdisk build-37** (8c6bdaee), parent a8198be0 and
restore RECOVERY 8763860c. Copied to `C:\Users\Patrick\tools\trial-romram-20261104\int11\`
and `...\int11-rtc\` with PROVENANCE.txt (sha256 verified). Device data inside: never publish.
The -rtc pack is for OWNER GATE S-RTC only.

## 7. Combined PASS checklist (trial DTB, ROM-RAM build-37)

Vehicle as before: ROM-RAM RECOVERY (shim bbea959, ramdisk build-37), restore RECOVERY 8763860c
afterwards. Finish everything by ~585 s on PID1's clock (CLOCK_MONOTONIC: includes s2idle,
excludes deep sleep; budgets in section 8).

**Boot (int10 + eff-1 + gpu-pm-1 + hw-1 + sleep-1 probe lines):**
- r1, the A2 gate: `audio A2 gate open (no-deadline gate): no watchdog deadline; CL0 watchdog
  running with reset; A2 boots for the A5 service at the bring-up time, bounded`, `audio A2
  guard: no-deadline gate, ...`, `wdt (...): no deadline (no-deadline gate), running with reset
  ...`; no `deadline ... armed` line; `audio selftest A2: PASS ...` as before (the same boots);
  no `bounded pd-aud access ... not finished` line (the bounds now run; their trip is a
  failure);
- the int10 checklist (`integration-10.md` section 9, incl. the r1-r4 audio PM lines): A3 PASS
  ~20 s, A2 PASS, A5 card, `audio selftest A5: PASS`, `audio selftest PM: PASS ... client=1
  ...` at ~130 s;
- eff-1: big C2 armed at 45 s (cpu4-7 only), the four `idle-stats: window N ...` reports and
  `idle-stats: 4 scheduled window(s) done` by ~510 s; `cluster1 ... residency` c2 near int7
  (>= 83 %);
- gpu-pm-1: `mali PM trial: PASS ... pd="off"` (or `"already off"`) at ~160 s,
  `/sys/kernel/gpu/gpu_pm` `suspends=1 resumes=1 fenced=0 trial=PASS`, UI keeps rendering;
- int11: no `waits for the ... trial to end` line with realistic durations (if one appears, the
  trials ran in order anyway; note it);
- hw-1: `dmesg | grep "hw1 selftest"`: keys, hall, certify_hall, max77705-pmic
  (`haptic=gate-closed led=gate-closed`), spen, grip PASS; `getevent -lt`: KEY_POWER,
  KEY_VOLUMEUP/DOWN and 02bf on `gpio_keys`; hall SW_LID; S Pen `sec_e-pen`; grip REL_MISC;
- sleep-1: one `gpio_keys` input device (4 keys; no second gpio-keys device, no `-EBUSY` GPIO
  request error), `exynos9810 EINT wake: armed`, `sleep: ... armed: deep = SYS_SLEEP ...
  default mem_sleep s2idle`, `display: ... DISPLAY RETENTION TRIAL`, `deep system sleep stops
  DECON-F`, UFS `system sleep: spm_lvl 5 (device POWERDOWN, link OFF ...)`, watchdog `deep
  system sleep keeps it armed`, TMU `system PM: AP_SUSPEND/AP_RESUME`;
  `cat /sys/power/mem_sleep` = `[s2idle] deep`.
- Absent: WARN/BUG/lockdep, `fenced`, `bounded pd-aud access`, `off NOT confirmed`, `fail
  closed`, `system suspend refused` (no stream open at 130 s), `INVALID`.

## 8. Sleep test plan (after `idle-stats: 4 scheduled window(s) done`, ~510 s)

Order: T1 (no gate) -> T2 (owner present) -> T3 (OWNER GATE S-RTC, the -rtc pack). Details,
failure signatures F1-F10 and recovery: `sleep-1.md` 11.1-11.5.

**Clocks and the PID1 budget (r2).** ROM-RAM PID1 restarts once CLOCK_MONOTONIC passes 600 s
(it is frozen during a suspend and acts right after the thaw, i.e. right after the wake).
- **s2idle** (T1, Lineage's own suspend, and any deep request the arbiter demotes to s2idle):
  `cpuidle-exynos9810.c:646` sets `enter_s2idle = NULL`, so the CPUs use their ordinary idle
  states and timekeeping is never frozen (`tick_freeze()` is reached only through
  `cpuidle_enter_s2idle()`). CLOCK_MONOTONIC, BOOTTIME and jiffies advance: **every second of
  s2idle counts toward the 600 s**.
- **deep** (SYS_SLEEP, T2/T3): timekeeping is suspended in syscore; CLOCK_MONOTONIC and jiffies
  stop, BOOTTIME/REALTIME get the slept time from rtc0 at resume (`arm,no-tick-in-suspend`).
  Deep sleep time does not count.
- One sleep test per boot, started right after `idle-stats: 4 scheduled window(s) done` (~510 s;
  later if a trial waited for the token). Read PID1's clock before each step:
  `grep -m1 "now at" /proc/timer_list` (ns). Never start a step whose end could pass ~585 s.

| Boot | Steps | Latest start (PID1 clock) | Sleep length | Ends by |
|---|---|---|---|---|
| T1 (int11-r1) | T1.2 keys (~10 s), T1.3 `sleep 15; echo mem` (s2idle), T1.4 checks | T1.3 command by 525 s | **s2idle <= 15 s**: press power within 15 s of the entry line | ~565 s |
| T1 (same boot, optional) | T1.6 cable-in demotion check: `echo deep > /sys/power/mem_sleep`, `sleep 5; echo mem` | 570 s | demoted to **s2idle <= 5 s** | ~585 s |
| T1b (int11-r1, a fresh boot) | T1.5 Lineage's own suspend | screen off by 520 s | **s2idle <= 60 s**, then power | ~590 s |
| T2 (int11-r1, a fresh boot) | `echo deep`, `sleep 25; echo mem`, cable pulled, 3 min, power, checks <= 30 s | command by 520 s | deep 3 min (not counted) | ~575 s |
| T3 (int11-rtc-r1) | awake alarm `+10` (~15 s), then `echo deep`, `echo +120 > .../wakealarm`, `sleep 25; echo mem`, cable pulled | awake alarm by 515 s, deep command by 535 s | deep ~95 s (not counted) | ~580 s |

If T2's or T3's deep request is demoted to s2idle (a veto: `deep request: s2idle instead,
vetoes ...` in the ring), the sleep **does** count: PID1 restarts right after the wake. That is a
valid T2/T3 outcome (the veto line is the result); repeat with the veto removed.

**T1: s2idle, power-key wake (no owner gate).**
1. Boot int11 trial; the section 7 boot lines.
2. `getevent -l`: power, vol up/down, Bixby, one press/release each, on `gpio_keys`.
3. By 525 s on PID1's clock: `adb shell 'nohup sh -c "sleep 15; echo mem >
   /sys/power/state" >/dev/null 2>&1 &'` (cable in: s2idle anyway); press power within 15 s of
   `PM: suspend entry (s2idle)`. PASS: `PM: suspend entry (s2idle)`, the audio service stops
   (`audio A5: system suspend: service suspended, DSP stopped (clean)`), Mali `system suspend
   N: DVFS parked ... G3D domain off`, UFS SSU POWERDOWN accepted (no `diagnostic rejects SCSI
   opcode 1b`), resume on a power press within 1 s: UFS full reset/init, then normal reads;
   `audio A5: ABOX service running again after system resume`, `ABOX service running: register
   cache synced`; Mali resume power-on; `last_resume_reason` = the gpio-keys IRQ; KEY_POWER seen
   by Android; `PM: suspend exit`.
4. After it: `/sys/devices/platform/17c50000.abox/audio_pm` `suspends>=2 resumed>=2 failed=0`
   (trial + T1), `/sys/kernel/gpu/gpu_pm` `suspends=2 resumes=2`, a sound plays (if the HAL
   plays one), the UI renders, touch works.
5. (T1b, a fresh boot: it does not fit after steps 3-4) Lineage's own suspend: screen off by
   520 s, wait at most 60 s, power key; `cat /sys/kernel/debug/suspend_stats` shows success, no
   `fail`.
6. (optional, by 570 s) the cable-in demotion: `echo deep > /sys/power/mem_sleep`, `nohup sh -c
   "sleep 5; echo mem > /sys/power/state" &`, power within 5 s: `deep request: s2idle instead,
   vetoes usb-host`.

**T2: deep sleep, power-key wake, cable unplugged (owner present).** As `sleep-1.md` 11.2:
`echo deep > /sys/power/mem_sleep`, `nohup sh -c "sleep 25; echo mem > /sys/power/state" &`,
pull the cable within 20 s, wait 3 min, press power. PASS lines in order: `deep request: deep
allowed` (the retention trial lets the display gate pass), `PM: suspend entry (deep)`, DPU
`DECON-F stop ... RUN_STATUS 0`, TMU `AP_SUSPEND ... ack`, UFS link off, `Disabling non-boot
CPUs`, `exynos9810 EINT wake: PMU 0x60c ...`, `sleep: deep: CPU_SUSPEND ...`; after the press
`deep resume: DECON-F restart ... FRAME_COUNT a -> b`, `deep cycle: slept ... WAKEUP_STAT=0x1 ...
EINT_PEND ... 0x10`, `last_resume_reason` = power key, audio and GPU resume lines as T1, screen
and touch usable, `/proc/uptime` and `date` advanced by the real time (±2 s), PID1's clock
(`/proc/timer_list` "now at") by only the awake part. The cable-in demotion is T1 step 6.
F6/F7 (display not restorable) = the display off/on path is needed before any daily deep sleep
(section 9).

**T3: deep sleep, PMIC RTC alarm wake (OWNER GATE S-RTC + owner present; the int11-rtc pack).**
As `sleep-1.md` 11.3: probe lines `PMIC IRQ armed ...`, `write policy sealed ...`; an awake
alarm (`echo +10 > /sys/class/rtc/rtc0/wakealarm`); then deep with `echo +120 >
.../wakealarm`, cable pulled, untouched: back at ~120 s, `WAKEUP_STAT=0x1`, EINT_PEND gpa0
bit 1, `last_resume_reason` = s2mps18-irq.

**Daily DTB** (not packed; its first boot is a trial): no trial lines at all, `mem_sleep`
`[s2idle] deep`, `display: deep only while nothing scans out` (no retention trial), Lineage's
own s2idle suspend works with the screen off and wakes on power/Bixby/hall; `echo deep` then
still sleeps s2idle while the display scans out (`deep request: s2idle instead, vetoes
display`).

## 9. Remaining suspend blockers (until sleep-2)

- **Display (sleep-1 G10, gpu-pm-1 audit #16):** no display off/on path yet (design
  `sleep-1.md` 6.3.1). The daily DT never sleeps deep while DECON-F scans out, i.e. with the
  panel in adopt mode it practically always uses s2idle, with the panel and DECON scanning DRAM
  during it (power, not a veto). The trial DTB's retention trial is only for T2's question.
- **Touch (`sec_ts_y771.c`, audit #16):** no system PM ops: the controller stays powered and
  scanning through s2idle (power, and possible wakeups through its IRQ), as int10.
- Also from the audits: the TEE notifier (#11) when the TEE comes back; a lock-by-lock DHD
  wakelock audit (#14); the modem (CP) never booted (G11; MIF stays up in deep); S Pen and grip
  IRQs through s2idle are untested (hw-1's own test plan item 7 asks for one suspend cycle).

## 10. Failure signatures (new in int11)

`sleep-1.md` 11.4 (F1-F10), `gpu-pm-1.md` 6, `efficiency-1.md`, `integration-10.md` 10 apply.
New:

| Log | Meaning |
|---|---|
| `audio selftest PM: waits for the GPU PM / idle-stats window trial to end` (or the GPU/idle-stats equivalents) | the token held the trial back; it runs right after the holder (order kept) |
| a second gpio-keys input device, or `gpio-keys ... failed to get gpio ... -16` | the gpio-keys resolution is broken (would mean sleep-1's node came back) |
| `PM: Device ... failed to suspend: error -16` from abox | audio refused: a stream was open (4.9 parity) |

## 11. Risks

- R1: none of sleep-1, hw-1, gpu-pm-1 (or eff-1's daily C2) has run on hardware; int11 is their
  first combination. T1 is the first real system sleep of this port with everything bound
  (Mali, UFS, audio service, sensor hub, Wi-Fi/BT, S Pen, grip).
- R2: UFS full reinit at every resume (spm_lvl 5, also for s2idle): untested on this host
  (sleep-1 R3); T1 checks it first.
- R3: the audio service reboot after every resume and the readiness wait (int10 r1-r4) run for
  the first time in a real suspend; T1 checks the counters.
- R4: deep sleep display retention unknown (sleep-1 R1, T2 only).
- R5: the daily DTB gets big C2 (eff-1) and the sleep path together: if either misbehaves on
  hardware, the daily boot is affected; run the trial pack first.
- R6: the trial token is new integration code (small; trial DTB only). A trial that never ends
  would hold the others back: every holder's own bounds end it (audio: its deadlines; GPU: one
  bounded item; idle-stats: the window length).
- R7: S-RTC as in sleep-1 (R7/R10): only the -rtc pack, only after the owner's go.
- R8: the packs contain device data (calibration, MACs): 0600 on gekko, never published.
- R9 (r1): the trial now runs every A2/A5 pd-aud bound (no deadline). They have run in no
  trial so far (only in the daily DTBs, never booted); a false trip would end the boot through
  the CL0 watchdog with a `bounded pd-aud access "..."` line naming the section.
- R10 (r1, r2): the C2-LOST detector has never run across a system sleep. In s2idle it keeps
  pinging the big cores in C2 every 2 s (section 12 row 8); a real failure of a core to wake from
  C2 during s2idle would end the boot through C2-LOST, as at run time.
- R11 (r2): s2idle is only ordinary idle on this port (`enter_s2idle = NULL`,
  `cpuidle-exynos9810.c:646`): the tick is not frozen, the timers and non-freezable works keep
  running (C2 detector scans, MUIC poll, ...), and the LITTLE cluster only has WFI, so s2idle
  saves less than it could. **Next step (efficiency/sleep tracks, not a change here):** evaluate a
  real `enter_s2idle` on the deepest safe cpuidle state (big C2; what LITTLE and CPU0 may use),
  which freezes the tick and timekeeping in s2idle, and what the C2 detector and the MCT
  broadcast need for it.
- **eff-2 note** (`crownlte-eff-2`, `efficiency-2.md` section 1): with DT `samsung,s2idle` on the
  cpuidle node (the eff2 DTBs) s2idle is real: C2 where armed, an s2idle-only WFI state elsewhere,
  the tick frozen on every CPU and timekeeping suspended by the last one. R10's pings stop (no
  scan while frozen), R11 is addressed, and **s2idle no longer counts toward PID1's 600 s**
  (section 12 row 13: CLOCK_MONOTONIC stops, as in deep). Without the property: as written here.

## 12. r1 (Sol R1): the A2 no-deadline gate in the sleep-test DTBs; deadline audit

**R1-S1 [blocker].** The trial DTB inherited `samsung,abox-a2-deadline-ms = <700000>` from the
int10/gpupm1 trial. With it the A2 gate installs the CL0 watchdog petting deadline
(`s3c2410wdt_crownlte_set_deadline()`, `pet_deadline_ns`), and `s3c2410wdt_suspend()` refuses
every suspend that would stop the watchdog while a deadline is installed
(`s3c2410_wdt.c:1834`, `suspend refused: watchdog under a deadline`): every s2idle, T1
included, and a deep request the arbiter demotes to s2idle (the deep-only keep-armed path
applies only to `PM_SUSPEND_MEM`). The deadline is CLOCK_BOOTTIME (`ktime_get_boot_fast_ns()`),
so a deep sleep (T2/T3, 3 min) would also eat its remaining time, while PID1's CLOCK_MONOTONIC
deadline does not count deep sleep (r2: it does count s2idle, section 13).

**Change (1af72470e).** `exynos9810-crownlte-romram-v23a-int11.dts` deletes the property (the
-rtc DTB includes it): the A2 gate is the int8/int10 no-deadline gate, as in the daily DTB.
What stays: the A2 boots at `samsung,abox-a2-selftest-ms` (25 s), which the A5 service needs;
the guard's requirement that the CL0 watchdog runs, is petted and has the reset enabled; every
bounded pd-aud section (bring-up 90 s, first reads 1 s, service calls 1 s, the stop 5 s, the PM
steps 5 s, the resume boot 30 s), which are no-ops under a deadline and therefore run now; the
final stops (CL0 watchdog stop, diagnostic restart). What goes: the 700 s end-of-boot reset of
the trial gate (the PID1 restart at 600 s of CLOCK_MONOTONIC ends the trial boot) and the A2
`too close to the watchdog deadline` refusal. Nothing else in the trial depended on the A2
deadline: the A3 check and DCVDD, the A5 card and the audio PM trial use the guard and the
bounds, which work in both modes (the daily DTB already runs exactly this). Kernel unchanged.

**Audit: every watchdog, deadline and timer in the int11 trial DTBs** (both variants) that could
refuse a suspend or expire across a sleep. r2: the two sleep types differ. In **s2idle** the CPUs
only idle (`enter_s2idle = NULL`), timekeeping runs, jiffies and CLOCK_MONOTONIC advance, and
timers and non-freezable work items run (frozen: user space and freezable workqueues). In **deep**
(SYS_SLEEP) timekeeping is suspended, the secondaries are offline and jiffies stop.

| # | Item | Clock / mechanism | Across a sleep | Status |
|---|---|---|---|---|
| 1 | A2 gate deadline (`samsung,abox-a2-deadline-ms`) | wdt `pet_deadline_ns` (BOOTTIME) + an absolute BOOTTIME hrtimer that stops petting | refused every suspend; would expire during a deep sleep | **removed (r1)** |
| 2 | audio A1 deadline (`exynos9810-audio-a1.c`, the only other `set_deadline` caller besides S0) | wdt deadline | would refuse suspend | inactive: no audio-a1 node in any int11 DTB |
| 3 | suspend S0 deadline (`exynos9810-pm.c`) | wdt deadline | would refuse suspend | inactive: no `samsung,exynos9810-pm` node (S0 diagnostics are not in int11) |
| 4 | CL0 watchdog itself (`timeout-sec` 30) | hardware counter, petted by the driver | s2idle: stopped by its suspend and restarted at resume (sleep-1 keeps that); deep: `samsung,keep-armed-in-deep-suspend` keeps it counting with the 60 s suspend timeout | as sleep-1 designed; T2 waits 3 min on purpose to learn whether it counts in SYS_SLEEP (`sleep-1.md` F5); the sleep driver refuses deep if an armed watchdog has no reset or petting stopped |
| 5 | final stops (`s3c2410wdt_crownlte_stop_petting()`): A2 bounds/SysMMU hold/left running, A3 unconfirmed LDO34 off, C2-LOST, MCT fault | latch: no reload ever again | a latched stop refuses every later suspend (`... no longer petted`) | correct: fault states only, the boot is ending |
| 6 | A2/A5 bounds (r1: active) | delayed work on another CPU (jiffies), per section | no section is open across either sleep: the PM steps begin and end inside the suspend/resume callbacks (before the s2idle loop / the deep entry, after the wake), the resume boot runs after the thaw, and the A5 open wait is in user tasks that the freezer unwinds (`-ERESTARTSYS`). s2idle: jiffies run, but no bound timer is pending. deep: jiffies stop | fine: cannot false-fire in either |
| 7 | C2: `samsung,c2-arm-delay-ms` 45 s | one-shot | before any sleep | fine |
| 8 | C2-LOST detector (`cpuidle-exynos9810.c` `e9810_det_*`) | scan every 2 s (`system_highpri_wq` on CPU0, not freezable); a CPU in the firmware stage > `E9810_DET_FW_MIN_MS` (1 s), then a ping, 200 ms, a reschedule IPI, 200 ms | **s2idle: keeps scanning**; the big cores sit in C2 (the deepest state `cpuidle_find_deepest_state()` picks) for the whole sleep, so every scan pings them; a core in C2 answers within its exit latency (IPIs are SGIs, not touched by `suspend_device_irqs()`), so no false verdict, only a real loss is reported; each scan wakes the big cores (power, R11). **deep**: the scan does not run (jiffies stop), the secondaries are offline and skipped; after the wake the stage timestamps are fresh | fine by design; no `samsung,c2-lost-drill`, no `samsung,mct-local-timers`. Never exercised across a system sleep (R10) |
| 9 | A2 resume boot / audio PM trial / GPU PM trial | freezable work, bounded | run after the thaw; a real suspend in the audio trial's cycle makes it INVALID (int10 r4) | fine |
| 10 | idle-stats windows 180-510 s | `system_long_wq` delayed works (jiffies, not freezable) | s2idle inside a window: the window ends on time and measures the s2idle period; deep inside a window: jiffies stop, the window stretches in wall time | the sleep tests run after the windows (section 8) |
| 11 | one-shot self-tests: A3 20 s, A2 25 s, BT 40 s, boot QoS 40 s, perf 60 s, booster 95 s, ADC/battery 104-107 s, A5 90 s, shub 150 s | one-shot works | all before the sleep tests | fine |
| 12 | A4a tone times | - | - | node disabled |
| 13 | ROM-RAM PID1 (build-37 `init.c`) | the 600 s deadline: CLOCK_MONOTONIC samples plus a tick bound of (600 + 30) s of 100 ms `nanosleep()` ticks; the log loop's 2-50 ms `nanosleep()`; no BOOTTIME, `alarm()`, `timerfd` or itimer | **s2idle counts** (CLOCK_MONOTONIC runs; PID1 is frozen and restarts the boot right after the thaw if 600 s passed); **deep does not** (CLOCK_MONOTONIC stops). The tick bound only counts PID1's own wakeups, so it never runs out first | per-test budget in section 8 (r2) |
| 15 | sensor hub: the SSP debug watchdog (`ssp_debug.c` `debug_timer`, 5 s: `reset_mcu` on missing IRQs/timeouts) | timer_list (jiffies) | stopped before every suspend and re-armed after it: bbd's PM notifier (`bbd.c:1678` PM_SUSPEND_PREPARE -> `ssp_bbd_suspend()` -> `disable_debug_timer()`, `:1683` PM_POST_SUSPEND -> `ssp_bbd_resume()`), s2idle and deep alike (4.9 behaviour) | fine |
| 16 | sensor hub: the S2 session watch (`crownlte_shub_s2.c` `s2_watch`, 1 s) | delayed work | checks whether lhd still has a live thread, not a time-out; a frozen lhd counts as alive | fine |
| 17 | MAX77705 MUIC poll (2 s, `system_wq`, not freezable) | delayed work + I2C read | s2idle: keeps polling (a 2 s wakeup on CPU0); a read that fails while the I2C controller is suspended is ignored (no action, no log); deep: stops with jiffies | fine (power only, R11) |
| 14 | the PMIC RTC alarm (-rtc only) | RTC alarm 0 | the intended T3 wake | OWNER GATE S-RTC |

**r1 build and tests (tree 1af72470e).** Kernel unchanged (Image 915ae403, config 1b89933b);
W=1, guard and every host test rerun with the section 5 results: W=1 (forced) 0 warnings/0 errors on the
same 20 C files (the mali platform files through the kbase Kbuild: 6 recompiled, 0); Image
rebuild 0 warnings, a further `make Image` compiles nothing; guard rc 0; shub-tlf 84 PASS,
e9810-eint 102/0, shub-s3-model PASS, loglimit PASS, rail-outcome 864/0, e9810-sleep-test
102/0, audio-pm-model PASS (23178 states) with its 6 mutations caught, A5b r2 15497/0, r3
34267/0. DTBs: 36 dtc warnings each; the composition check above (0 mismatches, deadline
property absent in the trial and -rtc DTBs); the daily DTB is unchanged (c5eda8cf).

**r1 artifacts.** `/mnt/ssd/int11/ko-r1`. The r1 Image (`c477837e0a6eaced87fab0e27a53ff81ab86d46850ceea6d1171051f8e44d154`)
is the same kernel as r0 (915ae403): the W=1 rerun relinked it, and the two Images differ only
in the banner's build number and timestamp (`#3 ... 21:49:56` vs `#5 ... 22:04:17`, two copies)
and the GNU build ID derived from them (32 bytes in all).

| File | sha256 |
|---|---|
| Image (tree 1af72470e) | c477837e0a6eaced87fab0e27a53ff81ab86d46850ceea6d1171051f8e44d154 |
| `exynos9810-crownlte-romram-v23a-int11.dtb` (r1, packed) | e824959d4b3439e098c1d54e7ba104c525ef7fbf2ca0e7fd77328930a77d7b04 |
| `exynos9810-crownlte-romram-v23a-int11-rtc.dtb` (r1, packed) | a756097c28f9cb7fdbe0abb960f64453723f9248990a381cf5675c3b42dce154 |
| `exynos9810-crownlte-int11.dtb` (daily, unchanged, not packed) | c5eda8cf37d6e014f23c230f3bb98c478eb57639fd26f75d29a1321c0927cf5d |
| config (unchanged) | 1b89933bd00e4f40046a634c6742797e63cc52b13c153d34c189bddbec0f63b6 |
| `rom-ram/pack-romram-int11-r1/recovery.img` (68149248 bytes, 0600; loader 0a27305c) | eb15bd2060f78b13874be15edde2fffbb6f89c08ccb162f6ff9d2d11d63f06d6 |
| `rom-ram/pack-romram-int11-r1/manifest.json` (0600) | 49f8bd2cb745546d763c07464e3d62b02e17b4066c096357d97c6fe07dca728f |
| `rom-ram/pack-romram-int11-rtc-r1/recovery.img` (68149248 bytes, 0600; loader e6c3a5cf) | 8cf43af19db137088fac0f3e5a3b7bc39f2b2aead9e191d7134a9f32a288e69d |
| `rom-ram/pack-romram-int11-rtc-r1/manifest.json` (0600) | 543687a0f4d8ba697c6f1f2580337010f437f429fec13ee97403e46ba60d517f |

`/mnt/ssd/int11/pack-i11-r1.sh` (shim bbea959, ramdisk build-37, parent a8198be0, restore
8763860c). Copied to `C:\Users\Patrick\tools\trial-romram-20261104\int11-r1\` and
`...\int11-rtc-r1\` with PROVENANCE.txt (sha256 verified); the r0 `int11\recovery.img` and
`int11-rtc\recovery.img` deleted after that. The r0 packs refuse every s2idle (R1-S1): do not
use them for the sleep tests.

## 13. r2 (Sol R2): s2idle keeps the clocks running

**R2-S1 [should].** The r1 text said the PID1 deadline counts "awake time only". That holds for
deep sleep, not for s2idle: `cpuidle-exynos9810.c:646` sets `enter_s2idle = NULL` on the C2 state,
so `cpuidle_idle_call()` takes `cpuidle_find_deepest_state()` and the ordinary `enter` in s2idle,
`tick_freeze()` (reached only through `cpuidle_enter_s2idle()`) never runs and timekeeping is
never suspended. CLOCK_MONOTONIC and jiffies advance through s2idle. A 60 s s2idle started near
the old ~540 s limit would pass PID1's 600 s and restart the boot at the wake.

Corrected (doc only, no code or DT change):
- the timeline (3.1): the 600 s PID1 restart is CLOCK_MONOTONIC: s2idle counts, deep does not;
- section 8: the clock rules, how to read PID1's clock, and a budget per test boot (T1 s2idle
  <= 15 s with its command by 525 s; T1.6 demotion check <= 5 s by 570 s; Lineage's own suspend
  in its own boot, <= 60 s from 520 s; T2 command by 520 s; T3 by 515/535 s; everything ends by
  ~585 s); a demoted deep request counts as s2idle;
- the audit (section 12): rows 6, 8, 10 and 13 split by sleep type, rows 15-17 added (the SSP
  debug watchdog, the S2 session watch, the MUIC poll). Re-checked: no jiffies-based bound or
  detector can false-fire across an s2idle period. The A2/A5 bounds have no section open across
  either sleep; the C2-LOST detector keeps pinging in s2idle and the pinged cores answer; the SSP
  debug watchdog is stopped around every suspend by bbd's PM notifier; the S2 watch is a liveness
  check, not a time-out; the CL0 watchdog is stopped in s2idle (row 4);
- risks R10 (C2 detector across a sleep) and R11 (s2idle without `enter_s2idle`: limited
  savings; next step for the efficiency/sleep tracks: a real `enter_s2idle` on the deepest safe
  state).

The r1 packs (`int11-r1`, `int11-rtc-r1`) are unchanged; their PROVENANCE.txt quote the new
budget.
