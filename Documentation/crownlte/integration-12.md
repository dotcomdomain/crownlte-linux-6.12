# crownlte integration 12: int11 + sleep-2 + hw-2 + hw-3

Branch `crownlte-integration-12` from `crownlte-integration-11` 55286f7cf (int11 r2), with three
Sol-approved branches merged:

| Commit | What |
|---|---|
| a5e55f877 | merge `crownlte-sleep-2` 4a3e3b9c8: 4.9 screen off/on for blank and system suspend at the DPU domain level, touch SENSE_OFF/ON following the screen, 4.9 table-mode brightness, deep veto lifted with the domain off (`sleep-2.md`) |
| 9ef91b234 | merge `crownlte-hw-2` 54a8021ff: touch sec/tsp cmd + S Pen hook, thermal parity + thermistors, mDNIe, shared panel key state (`hardware-2.md`) |
| fef180b9c | merge `crownlte-hw-3` 623d1b257: microSD (dwmmc2), gate G-SD closed (`hardware-3.md`) |
| e10c6dd18 | integration code: sleep-2's display paths through hw-2's key gate, reapply state, mDNIe after the screen on, loglimits, trial token (section 2) |
| 84327362c | DTBs and `crownlte-int12.config` (sections 3, 4) |
| (this doc) | `Documentation/crownlte/integration-12.md` |

sleep-2 is based on sleep-1 c62845115 and hw-2/hw-3 on hw-1 0227548c3, both already in int11, so
each merge brings only its own branch. Build-only: nothing here has run on the phone.

## 1. Conflicts and resolutions

**Merge 1 (sleep-2):** no conflict. Its changes to `decon_drv.c`, `exynos9810-sleep.c`, the clock
and SysMMU drivers apply on int11 as on sleep-1.

**Merge 2 (hw-2):**

| File | Conflict | Resolution |
|---|---|---|
| `sec_ts_y771.c` | sleep-2: SENSE_OFF/ON wanted/acked state (`want_off`, `sense_off`), `screen_work` retry, display notifier with initial state, PM callbacks. hw-2: sec_cmd queue (`cmd_lock`, running/executing/reserved/dead), `mode_lock`, `spen_work`, `sec_ts_reapply_modes()` after an IC reset, cleanup. | Both. The write allow-list is hw-2's switch, with SENSE_ON/SENSE_OFF (length 0) in it. **IC reset** (status BOOT_COMPLETE, IRQ thread): the hw-2 modes are always restored (`sec_ts_reapply_modes()`: touch functions, glove/cover/pen scan mode, 4.9 order). SENSE_ON is re-sent only when the screen is on. With the screen off (`want_off` or PM-suspended) the IRQ thread sets `ic_reset_off` and queues `screen_work`, so the reset IC (sensing on after its boot) is turned off again by the screen worker; the IRQ thread never takes `screen_lock`. **Screen on:** every successful SENSE_ON in `sec_ts_screen_apply()` is followed by `sec_ts_reapply_modes()`, so a reset during screen-off, whose events the drain discards, cannot lose a mode (with hw2 off: the touch functions, as sleep-2). **Cleanup/shutdown:** hw-2 stop (cmd queue dead, `spen_work` and `cmd_work` cancelled), then `state_stopping` under `screen_lock`, an idempotent display unhook (notifier off, `screen_work` cancelled), then IRQ off, self-test cancel, power off. Lock order: `screen_lock` -> `event_lock`/`mode_lock`. New loglimits: `sec_ts_sense_ll` (SENSE/TOUCHFUNCTION write lines) and `sec_ts_screen_ll` (screen-follow lines); failures stay unlimited. |
| `exynos9810_acpm_tmu.c` | hw-2 and sleep-1 both implemented the 4.9 AP_SUSPEND/AP_RESUME IPC on the same DT property `samsung,suspend-ipc`: hw-2 `acpm_tmu_core_pm` (every suspend), sleep-1 `acpm_tmu_pm_ops` (deep only, AP_RESUME latch for the arbiter); duplicate field, DT read, includes, `.pm`. | hw-2's own doc leaves this to the suspend track: **sleep-1's implementation stays**, hw-2's `acpm_tmu_core_suspend/_resume` are not built. sleep-1's suspend/resume now set/clear hw-2's `ipc_suspended`, so READ_TEMP is refused in the AP_SUSPEND window as hw-2 intended. One `suspend_ipc` field, one DT read, both includes, hw-2's self-test work kept. AP_SUSPEND/AP_RESUME acks are loglimited (`acpm_tmu_pm_ll`); NO ACK is `dev_err`. |
| `dpu_9810/Makefile` | sleep-2's objects vs hw-2's optional `panel_mdnie.o` | both |
| `dpu9810.h` | sleep-2's `dpu_power_*` API vs hw-2's key table, static_asserts and key-gate API | both |
| `decon_drv.c` | include blocks | both |
| `panel_bright.c` | RESULT line: sleep-2 `d->pb_level` vs hw-2's `why` + `d->pb_target` | hw-2's `why` with sleep-2's `d->pb_level`, the level actually sent |

`panel_recovery.c`, `panel_ro.c`, `dsim_cmd.c` and `decon_drv.c` (except the includes) merged
without conflicts. Their semantics are reconciled in section 2.

**Merge 3 (hw-3):**

| File | Conflict | Resolution |
|---|---|---|
| `include/soc/samsung/acpm_mfd.h` | `struct acpm_mfd_write_policy`: sleep-1's S-RTC fields vs hw-3's `sd_rails` | all fields |
| `drivers/soc/samsung/acpm/acpm_mfd.c` | policy seal log line | sleep-1's arguments; hw-3's separate `microSD rail requests (gate G-SD)` line follows |

The microSD requests go through the update path (`acpm_mfd_sd_rail_request()`, exact LDO31/LDO2
requests, `exynos_acpm_mfd_sd_rails_policy()`). sleep-1's write-allow path (RTC registers, exact
IRQ-mask pairs) is unchanged. `s2mps18-acpm.c` merged cleanly.

## 2. Integration code (e10c6dd18)

**Level keys: one shared state, one gate.** hw-2 keeps the panel level keys a failed key-off may
have left on in `dpu_dev.panel_keys_left`. Every command window turns them off first, and windows
are refused while a key recovery is pending. hw-2 itself only fed mDNIe failures into that state.
sleep-2's sequences send their own 4.9 key bytes, and its screen off/on opens its windows under
`hw_lock` directly, so it bypasses `dpu_cmd_window_begin()`. Now:
- `dsim_cmd.c`: `dpu_dsim_tx()` tracks every level-key packet, whichever path sends it
  (brightness and its 4.9 tables, fixed set-bl, status and read-back key offs, ALPM, recovery
  tables, sleep-2 screen off/on tables, mDNIe). A key-on attempt sets its bit, because it may
  have reached the panel even with a DSIM error. A key off clears its bit only when it went out
  cleanly; a failed key off sets it. All key bytes come from hw-2's `DPU_KEYn_*` table
  (static_asserts). sleep-2's `pb_key2_on/off` already use it after merge 2.
- `decon_drv.c`: the gate is split out of `dpu_cmd_window_begin_keys()` as
  `dpu_panel_keys_gate(d, allow_keys_on, who)`. Window callers are unchanged (brightness requests,
  `dp_calibrate()`, the boot/reapply brightness, status, ALPM, recovery, mDNIe).
- `dpu_power.c`: `dp_off()` (from a lit screen) and `dp_on()` call the gate inside their own
  windows with `allow_keys_on`. Outstanding keys go off first, and **the screen off/on never waits
  for a key**.
- `panel_recovery.c`: the reset-pulse key clear moves into `pr_reset_pulse()`. It now covers the
  recovery and the sleep-2 screen on alike, and a key off that fails after the pulse (in the init
  tables) stays accounted (hw-2 cleared at the end of the recovery).
  `dpu_panel_keys_after_reset()` runs after the domain-level screen on's reset pulse: a key
  recovery still pending ends, and degraded mode ends.
- A key recovery that finds the screen off (-EAGAIN) is **deferred**, not failed: no degraded
  mode, no replay into a dark panel. The domain-level screen on resets the panel. The panel-level
  screen on queues the recovery again.

**hw-2 degraded mode vs sleep-2 screen off.** Degraded mode (keys possibly on, no key recovery
possible now) still lets commands through. Brightness, screen off/on and mDNIe keep working in it.
A domain-level screen off/on (the daily setting) pulses the panel reset, which clears the keys and
ends degraded mode. hw-2's degraded line said "no brightness control / screen-off power-off in
this tree"; it now reads "brightness, screen off/on and mDNIe keep working; key recoveries
continue rate-limited, a screen off/on clears the keys".

**`dpu_panel_reapply_state()`** (after a key recovery, panel_lock held) now replays sleep-2's
state, as hw-2's comment intended:
- the **panel power state**: with the screen not on (off, or FAILED and being retried), nothing is
  sent and nothing is lit (`reapply: screen not on, nothing sent`). The screen on sends the 4.9
  init table with the set-bl itself.
- the **user brightness**: `pb_sequence()` -> `pb_send_bl()` sends `pb_hw_level()`: the user
  request (`pb_req`) with the 4.9 floor through the 4.9 tables, or the fixed 44700 while the
  tables are refused (MTP mismatch) or before any request. That is the `pb_send_bl()` sleep-2's
  doc names.

**panel_ro.c read-only vs brightness control.** The DT `samsung,brightness-control` (int12 daily
and trial) selects sleep-2's path: every level goes to the DECON driver and the backlight reports
the level the panel will show. The read-only branch stays only as the fallback without the
property or without a bound DECON driver (-ENODEV). hw-2's comments that assumed read-only are
updated.

**mDNIe after the screen on.**
- `md_work()` does nothing while the screen is off (`dpu_power_off_now()`, or a window refused
  with -EAGAIN). It uses no retry and logs no FAIL line, and the request stays pending.
- Every sleep-2 screen on sends `DPU_MDNIE_EV_PANEL_RESET` (4.9 `mdnie_enable()` ->
  `mdnie_update()` after the display on: the panel went through sleep in/out). This resends the
  current mode.
- Unblank also sends `DPU_MDNIE_EV_UNBLANK` (4.9 light-notification off). hw-2 sent it only in
  adopt mode, after the `d->pwr` return.
- System suspend/resume keep hw-2's PM notifier. Its resend after resume waits for the screen on.

**Loglimit (owner rule).** New routine hot-path lines:
- `display power: screen off (...)` / `screen on (...)` (`dp_ll`, 32);
- touch sense/screen lines (`sec_ts_sense_ll`, `sec_ts_screen_ll`);
- TMU AP_SUSPEND/AP_RESUME acks (`acpm_tmu_pm_ll`).

Already limited by their branches: brightness requests (counters only, no line per request), mDNIe
applies (`md_ll_apply`), the SysMMU domain-off line (`sysmmu_mpd_ll`). Every failure line stays
unlimited. No limit ends a function.

**Trial token.** The sleep-2 display power trial and the hw2 thermal self-test claim the
`crownlte-trial.h` token. While another trial holds it they log one `waits for the <holder> trial
to end` line and retry every 5 s. The other hw-2/hw-3 self-test lines are probe/first-apply reports
(touch cmd at probe, display at the first mDNIe apply ~10 s, hw3 sd-rails at regulator probe).
They run before the first token trial (90 s), only read, and are part of normal function (the
mDNIe apply must not wait for a trial), so they take no token.

## 3. DT

New:
- `exynos9810-crownlte-int12.dtsi`: int11 dtsi + `sleep2.dtsi` + `hw2-touch`/`hw2-thermal`/`hw2-display`
  + `hw3-sd`;
- the daily `exynos9810-crownlte-int12.dts`;
- the trial `exynos9810-crownlte-romram-v23a-int12.dts`;
- `exynos9810-crownlte-romram-v23a-int12-rtc.dts`.

| | Daily `int12` | Trial `romram-v23a-int12` | Trial `-int12-rtc` |
|---|---|---|---|
| base | int11 daily (gpupm1 daily + int11 dtsi) | int11 trial (gpupm1 trial + int11 dtsi, A2 no-deadline gate) | the int12 trial |
| sleep-1 (s2idle default, deep via arbiter, UFS, TMU AP_SUSPEND deep-only, wdt in deep, keys) | yes | yes | yes |
| sleep-2: screen off/on at the domain level (`display-power-control`, `-off-domain`, pd cal-id/smc, PHY isolation), DECON-F stop-on-deep deleted | yes | yes | yes |
| sleep-2: touch follows the screen | yes | yes | yes |
| sleep-2: brightness control, floor 20000, MTP check | yes | yes | yes |
| sleep-2 display power trial | no | **242 s** (token) | yes |
| sleep-1 display retention trial | no | **no** (the screen off powers the domain off; as the sleep-2 trial) | no |
| hw-2: touch cmd + S Pen hook | yes | yes | yes |
| hw-2: thermal parity + thermistors | yes | yes | yes |
| hw-2: thermal self-test lists | **deleted** | yes (90 s, token) | yes |
| hw-2: mDNIe (first apply 10 s) | yes | yes | yes |
| hw-3: microSD dwmmc2, G-SD closed | yes | yes | yes |
| hw-1, big C2, GPU PM, audio as int11 | as int11 daily | as int11 trial | as trial |
| PMIC IRQ + RTC wake alarm (S-RTC) | no | no | **yes** |
| bootargs | `panic=30 ro sched_verbose` | `+ no_console_suspend` | as trial |

Checked on the flattened DTBs (`/mnt/ssd/int12/i12check.py`, phandle-aware). Expected = base tree
plus each part's delta (set/delete), compared property by property:
- daily int12 = int11 daily + (sleep1 trial -> sleep2 trial) + (hw1 -> hw2 daily) + (hw2 -> hw3
  daily) - the display trial property - the two hw2 thermal self-test lists: 153 properties differ
  from int11 daily, **0 mismatches**;
- trial int12 = int11 trial + (sleep1 trial -> sleep2 trial) + (hw1 trial -> hw2 trial) + (hw2
  trial -> hw3 trial), display trial 200000 -> 242000: 157 properties, **0 mismatches**. The
  sleep1 -> sleep2 part removes the retention trial;
- int12-rtc = int12 trial + (sleep1 trial -> sleep1-rtc): 9 properties, **0 mismatches**.
- daily DTB: no trial/self-test property except int10's A2 boots at 25 s and the A3 check at 20 s
  (card prerequisites, as int11 daily); no `stop-on-deep-suspend`, no `retention-trial`, no
  `sd-rail-update`. gpio-keys nodes: `gpio_keys`, `hall`, `certify_hall`; one `/dwmmc2@11500000`.
- Every DTB: 36 dtc warnings, the int7-int11 set.

### 3.1 Trial timeline (trial DTB)

| Time | Event | Kind |
|---|---|---|
| probe | `hw2 selftest: touch PASS ...`, `hw3 selftest: sd-rails ...`, `display power: domain level ...` | reports |
| 1 s | boot brightness (4.9 table mode once calibrated) | |
| 8 s | panel recovery boot run | |
| 10 s | first mDNIe apply -> `hw2 selftest: display PASS ...` | report |
| 20 s / 25 s | A3 check / A2 boots | self-tests |
| 40-109 s | BT, big C2 45 s, perf, MCT, int7 self-tests, booster 95 s, ADC/battery 104-107 s | reports |
| 90 s | A5 self-test (reads); **hw2 thermal self-test** | report; token |
| 130 s | audio PM trial (~2-6 s) | trial, token |
| 160 s | GPU PM trial (< 1 s) | trial, token |
| 180-240 s | idle-stats window 1 | trial, token |
| **242 s** | **display power trial** (~16 s: dark 5 s, on, 5 s, dark ~10 s with the PM callbacks, on) | trial, token |
| 270-330, 360-420, 450-510 s | idle-stats windows 2-4 | trial, token |
| > 510 s | one sleep test per boot (section 8) | owner |
| 600 s CLOCK_MONOTONIC | ROM-RAM PID1 restart: **s2idle time counts**, deep time does not | |

The display trial ends ~258 s, 12 s before window 2. If it starts late (token), window 2 waits for
it, and the later windows shift by the same amount. `idle-stats: 4 scheduled window(s) done` then
comes later than 510 s; the sleep tests start after that line, whenever it comes.

## 4. Config: `arch/arm64/configs/crownlte-int12.config`

`crownlte-int11.config` + the hw-2 and hw-3 deltas (sleep-2 adds none: `crownlte-sleep2.config` =
`crownlte-sleep1.config`), through `olddefconfig`. Diff vs int11, set symbols only:

```
+CONFIG_CROWNLTE_SEC_THERMISTOR=y        (hw-2)
+CONFIG_FB_EXYNOS9810_PANEL_MDNIE=y      (hw-2)
+CONFIG_LCD_CLASS_DEVICE=y               (hw-2, selected by PANEL_MDNIE)
+CONFIG_MMC=y                            (hw-3)
+CONFIG_MMC_BLOCK=y
+CONFIG_MMC_BLOCK_MINORS=8
+CONFIG_MMC_DW=y
+CONFIG_MMC_DW_PLTFM=y
+CONFIG_MMC_DW_EXYNOS=y
+CONFIG_PWRSEQ_EMMC=y                    (MMC defaults)
+CONFIG_PWRSEQ_SIMPLE=y
+CONFIG_REGULATOR_CROWNLTE_ACPM_SD=y     (hw-3)
```
The file diff is +50/-2 lines; the rest are the `# ... is not set` lines of the new MMC menu. The
MMC/PWRSEQ/SDIO/thermistor/mDNIe/LCD/ACPM-SD block is line-identical to `crownlte-hw3.config`.

## 5. Build and tests

Tree 84327362c, `O=/mnt/ssd/int12/out`, `make ARCH=arm64 LLVM=-18`, config = `crownlte-int12.config`.

- **Full Image** from an empty output directory: rc 0. It has 73 warnings, all in the vendor Wi-Fi
  driver `bcmdhd_101_16`, the same 73 as int11's full build; none in changed code. A rebuild after
  the W=1 pass: 0 warnings. A re-make compiles nothing.
- **W=1** (forced rebuild, `/mnt/ssd/int12/w1-i12.sh`). The set is every C file int12 changes vs
  int11 55286f7cf, plus every includer of a header int12 changes. That is 160 files: the dpu
  directory, dw_mmc users, `acpm_mfd.h`, the clk-pd/sleep/display-model/sysmmu-sink headers,
  `crownlte_touch_pen.h`. 158 were compiled.
  - **0 warnings, 0 errors** on every file this config builds, among them `sec_ts_y771.c`,
    `crownlte_w9018.c`, `exynos9810_acpm_tmu.c`, `crownlte_sec_thermistor.c`, `decon_drv.c`,
    `decon_hw.c`, `decon_abi.c`, `dpu_power.c`, `dsim_cmd.c`, `panel_bright.c`,
    `panel_recovery.c`, `panel_mdnie.c`, `panel_ro.c`, `panel49/dimming.c`,
    `panel49/panel_brt49.c`, `exynos-iommu.c`, `clk-exynos9810-composite.c`,
    `clk-exynos9810-legacy.c`, `exynos9810-sleep.c`, `acpm_mfd.c`, `s2mps18-acpm.c`,
    `rtc-s2mps18-acpm.c`, `crownlte-acpm-sd.c`, `dw_mmc.c`, `dw_mmc-exynos.c`,
    `dw_mmc-pltfm.c`, `exynos9810-abox-a2.c`, `exynos9810-max77705-muic.c`, the sensor-hub files.
  - The Mali platform files go through the kbase Kbuild directory: 6 compiled, 0/0.
  - Errors appear only in files this config does not build: 28 foreign MMC host drivers (dw_mmc.h
    / sdhci includers for other SoCs), `clk-s3c64xx.c` and `exynos9810-audio-a1.c`. They were
    forced because they include a changed header. Their errors are architecture/config ones (none
    in int12 code).
  - `cal-if.c`, built and an includer of `acpm_mfd.h`, has one pre-existing W=1 error:
    `-Wmissing-prototypes` for its own `cal_dfs_set_rate_restore()` (line 187). The file is
    unchanged since int7, and the hw-3 header change has nothing to do with it. Not fixed here.
- **Sensor-hub guard** `crownlte-shub-guard.sh s2`: rc 0.
- **DTBs:** 21 built (`rom-ram/src/build-dtb.sh`), 36 dtc warnings each; the composition check in
  section 3.
- **Host tests** (`/mnt/ssd/int12/tests-i12.sh`), all rc 0:

| Test | Result |
|---|---|
| shub-tlf | 84 PASS, 0 failures |
| e9810-eint | 102 checks, 0 failed |
| shub-s3-model | PASS (S3 0 bad; 4.9/S2 18 of 38 bad, must be > 0) |
| loglimit | PASS, 0 failed |
| rail-outcome | 864 cases, 0 failed |
| e9810-sleep-test (sleep-1 + sleep-2) | 125 checks, 0 failures |
| **display-model-test (sleep-2)** | **3,078,589 checks, 0 failures** |
| **panel-brt-test (sleep-2)** | **198 checks, 0 failures** (44701 levels built; DT `mtp-expect` = the 4.9 oracle MTP) |
| audio-pm-model | PASS (23178 states, 222 final, every interleaving) + 6 mutations caught |
| A5b r2 / r3 models | 15497 interleavings 0 stalled / 34267 end states 0 stall |
| gen_mdnie (hw-2) | regenerated from the read-only 4.9 source: table data identical; one header comment line differs (the committed header names the doc path) |

## 6. Artifacts

Kernel build dir `/mnt/ssd/int12/ko` (`SHA256SUMS`):

| File | sha256 |
|---|---|
| Image | `05fc673d2884b4046180a22f125c1d93b3ecd4755d5864dc7f473f0c16e19c34` |
| config (`crownlte-int12.config`) | `cb37adf35edc7a8ba583b0d26916a86fcb094cc6895ccbbeee909730efc898f4` |
| DTB daily `exynos9810-crownlte-int12` (not packed) | `94347599bcd3a757bbd8ecc96f3f404c71b50f6dce36f722735ac954a01ad92d` |
| DTB trial `exynos9810-crownlte-romram-v23a-int12` | `8d6d607cc014f989a916259be1a59a8b5ba41191617a8c5c8ce476313fd77e1f` |
| DTB trial `exynos9810-crownlte-romram-v23a-int12-rtc` | `30587728bfb0e880317dccfcf3265fae6e19c2025103b22b3d74bc13c234645b` |

Packs (`/mnt/ssd/int12/pack-i12.sh`, shim bbea959, ramdisk build-37 `8c6bdaee...`, parent
a8198be0, restore RECOVERY 8763860c, mode 0600). They contain device data (MACs, calibrations):
do not publish.

| Pack | recovery.img (68149248 bytes) | manifest.json | loader |
|---|---|---|---|
| `rom-ram/pack-romram-int12` | `dac51787b3757f81c8079d47a1b61ec135c88fafd2821db670aecad008785eaa` | `cf655f0cfd2dc948e16b2895aee257598cc7886fcb19f1079c263af2a117d9a6` | `6fb3760f...` |
| `rom-ram/pack-romram-int12-rtc` (OWNER GATE S-RTC) | `9eb72bc263c8faebf84cf35f767eaead1cd423cddc5e1c9d78034fe91cff48c3` | `5256b1e5f472a18de2cc6711f9ca769bfb292fcb707de594d88aea3eb608473e` | `90452ef9...` |

PC copies with `SHA256SUMS` and `PROVENANCE.txt`: `C:\Users\Patrick\tools\trial-romram-20261104\int12\` and
`...\int12-rtc\`.

## 7. Combined PASS checklist (trial DTB, ROM-RAM build-37)

Vehicle as before: ROM-RAM RECOVERY (shim bbea959, ramdisk build-37); restore RECOVERY 8763860c
afterwards. Finish everything by ~585 s on PID1's clock (CLOCK_MONOTONIC: s2idle counts, deep does
not; `grep -m1 "now at" /proc/timer_list`).

**Boot (int11 lines, integration-11.md section 7, except the retention trial):**
- the A2 no-deadline gate lines; A3 PASS ~20 s, A2 PASS, A5 card + `audio selftest A5: PASS`;
  `audio selftest PM: PASS ... client=1` ~130 s; big C2 45 s; `mali PM trial: PASS` ~160 s;
  four `idle-stats: window N` reports and `idle-stats: 4 scheduled window(s) done`;
- hw-1: `hw1 selftest` keys/hall/certify_hall/max77705 (gates closed)/spen/grip PASS; one
  `gpio_keys` input device;
- sleep-1: `exynos9810 EINT wake: armed`, `sleep: ... armed ... default mem_sleep s2idle`,
  UFS spm_lvl 5, watchdog keep-armed, TMU `system PM: AP_SUSPEND/AP_RESUME IPC on channel N, deep
  sleep only`; `cat /sys/power/mem_sleep` = `[s2idle] deep`;
- **changed vs int11:** `display: deep only with the DPU domain off (sleep-2 screen off powers it
  off)`; **no** `DISPLAY RETENTION TRIAL`; **no** `deep system sleep stops DECON-F`.

**sleep-2 (sleep-2.md section 8):**
- `display power: domain level: blank and system suspend turn the screen off as 4.9 (...); no
  PMIC write, trial scheduled`;
- `panel-bright: brightness control: 4.9 table-mode sequence, floor 20000 ...`, then
  `4.9 table-mode brightness ready (0): MTP 00 49 12 70 ... (DT check match)` and
  `panel-bright: boot RESULT PASS ... read-back MATCH`;
- touch `running, sensing follows the screen (sleep-2)`;
- **display power trial at ~242 s** (after `idle-stats: window 1`): `trial start`,
  `screen off (trial): domain level ... domain off`, `screen on (trial) ... RDDPM 0x9c`,
  `trial 1 screen off/on: PASS`, `trial 2 suspend/resume with the screen off: PASS`,
  `trial done: 2 PASS 0 FAIL`; touch `sensing off`/`sensing on` lines; mDNIe `applied #N` after
  each screen on (loglimited: the first 20).

**hw-2 (hardware-2.md section 6):** `dmesg | grep "hw2 selftest"`: touch PASS (probe), display
PASS (~10 s), **thermal PASS (~90 s)**.

**hw-3 (hardware-3.md section 5):** `hw3 selftest: sd-rails PASS ... gate G-SD closed (read only)`,
`microSD rail requests (gate G-SD) refused`, the dw_mmc probe.

**int12 integration:**
- no `waits for the ... trial to end` line with realistic durations (if one appears, note it:
  the trials still ran in order);
- no `level key(s) ... possibly` line, no `display degraded`, no `key recovery deferred`;
- `/sys/devices/platform/16030000.decon_f/display_power`: `state on ... failed 0`, `trial_pass 2
  trial_fail 0`.

**Absent:** WARN/BUG/lockdep, `FAILED at`, `REFUSED`, `fenced`, `bounded pd-aud access`, `off NOT
confirmed`, `fail closed`, `system suspend refused`, `INVALID`, `NO ACK`.

## 8. Sleep tests T1-T3, now with the screen off

As integration-11.md section 8 (order, budgets, clocks), with sleep-2 in the path. One sleep test
per boot, started after `idle-stats: 4 scheduled window(s) done` (~510 s). A system suspend
always turns the screen off first, as 4.9 does (`dpu_pm_suspend()` -> `dpu_power_suspend()`), and
the resume turns it back on. That adds about 0.3 s and does not change the budgets.

| Boot | Steps | Latest start (PID1 clock) | Sleep length | Ends by |
|---|---|---|---|---|
| T1 (int12) | keys (~10 s), `sleep 15; echo mem` (s2idle), checks | command by 525 s | **s2idle <= 15 s**: power within 15 s of the entry line | ~565 s |
| T1 (same boot, optional) | cable-in demotion: `echo deep`, `sleep 5; echo mem` | 570 s | demoted to **s2idle <= 5 s** | ~585 s |
| T1b (int12, fresh boot) | Lineage's own suspend: power key blanks, autosleep | screen off by 520 s | **s2idle <= 60 s**, then power | ~590 s |
| T2 (int12, fresh boot) | `echo deep`, `sleep 25; echo mem`, cable pulled, 3 min, power, checks <= 30 s | command by 520 s | deep 3 min (not counted) | ~575 s |
| T3 (int12-rtc) | awake alarm `+10`, then `echo deep`, `echo +120 > wakealarm`, `sleep 25; echo mem`, cable pulled | awake alarm by 515 s, deep command by 535 s | deep ~95 s (not counted) | ~580 s |

A deep request demoted to s2idle counts (PID1 restarts right after the wake): note the veto line,
which is the result.

**T1 PASS (int11's T1 lines, plus):**
- before the suspend entry: `display power: screen off (system suspend): domain level ... domain
  off` (or the loglimit's summary), touch `sensing off`, the SysMMU domain-off line; Mali, audio,
  UFS as int11;
- after the wake: `screen on (system resume): domain level ... RDDPM 0x9c`, touch `sensing on`,
  mDNIe `applied` (the screen on's PANEL_RESET and the PM notifier's resend: one or two applies);
  the picture comes back at the brightness from before; touch works; `display_power` shows
  `failed 0`;
- `last_resume_reason` = the gpio-keys IRQ.

**T1b (Lineage's own suspend):** the power key blanks (`screen off (blank)`, `sensing off`), then
autosleep enters s2idle with the screen already off (the suspend callback finds it off). The power
key wakes and unblanks (`screen on (unblank)`, `sensing on`, mDNIe resend). `suspend_stats`:
success, no `fail`.

**T2 (deep, cable pulled, owner present):** `deep request: deep allowed` (sleep-2: the driver
reports `drv_capable 2`, the domain-level screen off powers the DPU domain off), `PM: suspend entry
(deep)`, `screen off (system suspend) ... domain off`, TMU `AP_SUSPEND ... ack` (the first 10 are
logged), UFS link off, `Disabling non-boot CPUs`, `sleep: deep: CPU_SUSPEND`. The noirq/syscore
check sees `display domain_on 0`. After power: `deep cycle: slept ...` with `WAKEUP_STAT=0x1`,
`screen on (system resume)` and the picture back, touch and mDNIe back, audio/GPU resume lines as
int11. `/proc/uptime` and `date` advance by the real time (±2 s); PID1's clock advances only by the
awake part. F6/F7 of sleep-1 (display not restorable) no longer apply: the screen on re-initialises
DSIM/DECON from the recorded SBoot values.

**T3 (int12-rtc, OWNER GATE S-RTC):** as int11 T3 (`PMIC IRQ armed`, `write policy sealed`, the
awake alarm, deep with `+120`, back at ~120 s, `last_resume_reason` = s2mps18-irq), plus the
screen off/on lines of T2.

## 9. Function tests (owner, daily-like use on the trial boot)

1. **Screen off/on:** power key 20 times (blank/unblank, ~10 s each). Each: `screen off (blank)` /
   `screen on (unblank)` (lines loglimited after 32), touch off/on, picture and brightness back,
   LiveDisplay mode kept. `display_power`: `failed 0`, `off N on N`.
2. **Brightness slider:** minimum -> maximum -> minimum. Visible steps; `display_power` `sent`
   rising, `failed 0`; requests below 20000 show as 20000; auto-brightness ramps coalesce
   (`same`/`rate` counters, at most one sequence per 20 ms). Brightness during screen off:
   `deferred` rises, and the screen on shows the last request.
3. **Touch cmd:** `cat /sys/class/sec/tsp/cmd_list`; `echo glove_mode,1 >
   /sys/class/sec/tsp/cmd; cat .../cmd_status .../cmd_result` -> `OK`, `glove_mode,1:OK`; after a
   screen off/on a gloved touch still works (the modes are re-sent after every SENSE_ON).
   `fw_update` -> `NG` (gate G-TSP-FW). S Pen hover with palm: no palm touches, also after a
   screen off/on.
4. **Thermal:** `hw2 selftest: thermal PASS`; thermal zone names and temps
   (`/sys/class/thermal/thermal_zone*/type,temp`), `/dev/thermal/tz-by-name`; a GPU load raises
   `thermal-gpufreq-0` above 80 C. Across T1/T2: no `NO ACK`, no READ_TEMP error after the
   resume.
5. **mDNIe:** LiveDisplay profiles change the picture; `cat /sys/class/mdnie/mdnie/mode`;
   `echo 1 > .../accessibility` (negative) and back; the mode survives screen off/on and T1/T2.
   No `mdnie: apply failed` while the screen is off.
6. **microSD (G-SD closed):** `hw3 selftest: sd-rails PASS ... (vmmc on|off)`; with a card and the
   rails left on by the boot firmware: `mmc0: new high speed SD...`, vold mounts it; otherwise one
   `vmmc: enable needs a PMIC write: gate G-SD closed, refused`. Card removal/insertion events.
   During T1/T2 with a card: a refused rail disable is a warning (`failed to disable vqmmc`), never
   a suspend abort.

## 10. Failure signatures (new in int12)

| Seen | Meaning |
|---|---|
| `level key(s) 0xN possibly still on: screen off/screen on proceeds` | a key off failed; the screen off/on went on; the domain-level screen on's reset clears it |
| `key recovery deferred: screen off` | a key recovery found the screen off; the next screen on handles it (not a failure) |
| `panel reset pulse: no level key outstanding, ...` | the screen on's reset ended a pending key recovery / degraded mode |
| `reapply: screen not on, nothing sent` | a key recovery's replay while the screen was not on (expected; the screen on sends the brightness) |
| `display degraded: ... proceeds (brightness, screen off/on and mDNIe keep working ...)` | keys possibly on and no recovery possible now; commands go on; a screen off/on clears it |
| `display power: trial waits for the <x> trial to end` / `hw2 selftest: thermal waits ...` | the token held the trial back; it runs right after the holder |
| `IC reset reported with the screen off: touch functions restored, sensing stays off` | touch IC reset during screen off; modes restored, SENSE_OFF re-sent by the screen worker |

The sleep-2, hw-2, hw-3 and int11 signatures are unchanged (their docs).

## 11. Risks

- R1: the key tracking moved to the DSIM layer is new integration code. It is conservative: a
  key-on attempt always marks the key, so at worst a later window sends an extra key off, which
  the panel accepts. It assumes every level-key packet goes through `dpu_dsim_tx()` as a 3-byte
  DCS long write with panel_lock held (true for all current paths: `pb_write`, `pr_tx`, `md_tx`,
  `dpu_panel_keys_off`).
- R2: the domain-level screen on is treated as a key recovery (reset pulse). At the panel level
  (no `display-power-off-domain`, not used in int12 DTBs) keys survive a screen off/on. The gate
  turns them off at the screen on and a pending recovery is queued again.
- R3: sleep-2 and hw-2 were each Sol-approved alone. Their interaction (reapply, keys, mDNIe after
  the screen on, touch modes after SENSE_ON) is new and not hardware-tested. The host models cover
  each branch's own logic (display model 3,078,589 checks, brightness 198, sleep 125). They do
  not model the key state across the two.
- R4: the display power trial moved from 200 s to 242 s to sit between idle-stats windows. If it
  starts late (token) it delays window 2 and shifts the later windows; the sleep tests wait for
  `4 scheduled window(s) done` anyway.
- R5: TMU: hw-2's every-suspend AP_SUSPEND is not built. s2idle sends no AP_SUSPEND (as int11);
  only deep does. READ_TEMP is refused only between AP_SUSPEND and AP_RESUME.
- R6: microSD with G-SD closed during system sleep: refused rail disables are warnings; card
  detect (gpa1-5) is not a deep wake source; a card change during deep is seen after the wake.
- R7: the hw2 thermal self-test lists are trial-only; the daily DTB deletes them (no 90 s report
  on daily).
- R8 (carried): the display power trial calls the DPU PM callbacks, not a real suspend; a real
  T1/T2 is the first real screen-off sleep. Deep sleep after sleep-2 depends on the SBoot value
  replay at the screen on (sleep-2 R-list).
- R9 (carried, int11): s2idle has no `enter_s2idle`, so s2idle time counts toward PID1's 600 s.
- Image hashes change on every relink (build number, timestamp, build ID); the packs record the
  Image they carry.
