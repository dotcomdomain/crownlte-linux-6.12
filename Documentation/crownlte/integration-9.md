# crownlte integration 9: integration 8 + sensor hub S3

Branch `crownlte-integration-9` from `crownlte-integration-8` 770eb2848 (Sol R3 approved).
Build only; this combination has not run on the phone.

| Branch | Tip merged | State |
|---|---|---|
| `crownlte-integration-8` | 770eb2848 (base) | Sol-approved (R3); int8-r3 pack built, not run |
| `crownlte-sensors-s3` | 05f3a5c41 | Sol-approved in 3 rounds; **not run on hardware** (`sensors-s3.md`) |

S3 brings:
- the exynos9810 EINT wake mask (PMU 0x60C) and the 4.9 analog/digital filter switch in
  pinctrl, armed only by `samsung,eint-wakeup-mask-offset = <0x60c>` and exclusive with S1c;
- gpa4's per-pin alive EINTs (GIC SPI 446/447) and SHUB_INT with HIFI/VDIS timestamps;
- HOST_REQ as a wake source (also for s2idle);
- the battery overheat notify in `max77705-ro-battery.c`;
- thermistor sysfs (read-only);
- the hub side of the haptic motor callback.

## 1. Merge and conflicts

`d380c0389` merges S3. **No textual conflicts.** Checked by hand where the task expected
them:

| Area | Finding | Resolution |
|---|---|---|
| `pinctrl-exynos.c` / `-arm64.c` / `.h` | int8 never touched pinctrl | S3 as is. New routine log lines got the loglimit rule (section 2) |
| `max77705-ro-battery.c` | int8 did not change it. Its only log cap is the existing `KICK_LOG_MAX`. S3's overheat notify logs only the first notify per boot (later ones are rate-limited to 1/s and not logged) | S3 as is |
| `ssp_*` (`ssp_data.c`, `ssp_iio.c`, `ssp_sensorhub.c`, `ssp_sysfs.c`, `ssp_i2c.c`, `ssp_dev.c`, `ssp_bbd.c`, `ssp.h`), `bcm_gps_spi.c` | S3's hunks do not touch any of int8's 9 limiter sites in these files. All are intact after the merge (2 each in `ssp_data.c`, `ssp_iio.c`, `ssp_sensorhub.c`, `ssp_sysfs.c`, 1 in `bbd.c`). The int8 batch rule (`batch.timeout && ret <= 0`) and enable rule are unchanged | both sides kept |
| DT | S3's `exynos9810-crownlte-romram-shub-s3.dtsi` re-includes the S2 dtsi. On top of int8, which already includes it, that would define the `ssp_*` labels twice | split, section 3 |
| Config | S3 changes no config | `crownlte-int8.config` unchanged: `olddefconfig` on it gives it byte for byte |

Guards kept on both sides: the S2 hub guards and the build guard (`crownlte-shub-guard.sh`),
int8's LDO34/LDO37 policies, outcome and bounds, and S3's arming refusals (offset exactly
0x60c, PMU regmap, S1c exclusivity, single owner), refused sleep on a failed 0x60C write,
and the restore-owed retry.

## 2. int8's loglimit rule on S3's routine hot-path lines (64a7a324a)

S3 adds lines that fire on every wake enable/disable (drivers' suspend/resume), every sleep
cycle, every vibration and every thermistor read. The same rule as int8 section 2.3
applies: the first N at info, then debug with an hourly count summary. Failures and
refusals are never limited.

| Line | N | Never limited |
|---|---|---|
| `wake enabled/disabled for irq ...: software only` / `... PMU EINT wake mask bit N` (`pinctrl-exynos.c`, `exynos9810_wkup_irq_set_wake()`) | 32 | `wake refused for irq ...` (warn) |
| `exynos9810 EINT wake: PMU 0x60c A -> B for the sleep`, `... back to ... after the sleep / at resume_early`, `EINT filters in sleep / after resume` (one shared limiter for the sleep lines) | 32 | a restore that did NOT read back; the refused sleep (`... write ... failed ...: sleep refused`, err) |
| `[SSP] ssp_motor_work_func : Motor state S, ret R` (`ssp_motorcallback.c`) | 32 | `ret < 0` |
| `[SSP] send_motor_state - En : S` (`ssp_i2c.c`) | 32 | the send failure (err line before it) |
| `[SSP]: show_thermistor ... N -- T` (`ssp_sysfs.c`) | 32 | `... - fail E` (err) |

Probe-time lines (`EINT filters at boot / now`, `armed`, `EINT mask ... at probe`, SHUB_INT
request, motor callback registered) are not limited. The routine `EINT filters` calls skip
their register reads and formatting entirely once they are quiet.

Helper change: `crownlte_loglimit.h` now takes its summary clock from
`ktime_get_mono_fast_ns()` instead of `ktime_get_boottime_ns()`. The pinctrl sleep lines run
in syscore suspend/resume with interrupts off, where `ktime_get_boottime_ns()` would hit
`WARN_ON(timekeeping_suspended)` on the late path. The fast accessor is safe in any context.
"Hourly" now means an hour awake, which is the right measure for a log flood. The host test
shim follows: `loglimit-test.sh` PASS.

## 3. DT

`exynos9810-crownlte-romram-shub-s3.dtsi` is now `#include` S2 + `#include` the new
`exynos9810-crownlte-romram-shub-s3-delta.dtsi`, which holds S3's content unchanged. The S3
trial DTB from this tree differs from the S3 branch's d2b24001 only by int8's
`samsung,shub-s2-report;` (checked, section 6).

- `exynos9810-crownlte-romram-v23a-int9.dts` (trial) = int8 trial + S3 delta. It has every
  self-test, the A2 deadline gate, the wake mask armed, no S1c, C2 not armed, and 0xff607000
  reserved.
- `exynos9810-crownlte-int9.dts` (daily) = int8 daily + S3 delta, with the wake mask armed.

## 4. Daily DTB decision: the wake mask is armed

Armed (`samsung,eint-wakeup-mask-offset = <0x60c>` + `samsung,pmu-syscon`, as in the trial):

1. **No sleep path runs today.** The PMU 0x60C write and its restore run only in syscore
   suspend/resume, that is, in a platform (deep) sleep, which 6.12 does not have.
   s2idle never writes 0x60C (sensors-s3.md 2.2, R4).
2. **Arming carries a probe-time protection the daily DTB needs.** S3 adds gpa4's chained
   parents (SPI 446/447) for SHUB_INT. Only an armed controller masks every EINT of a bank
   at probe, before those parents exist (`exynos9810_eint_mask_unrequested()`). An EINT the
   boot loader left unmasked would otherwise reach a chained handler with no mapped child and
   storm. Not arming would therefore also mean dropping SHUB_INT from the daily DTB.
3. **One configuration.** The trial DTB arms it, so a trial validates exactly what the daily
   DTB runs. When deep sleep lands, wake works without a DT change.
4. **What arming does on 6.12 today:** the 4.9 digital filters (0xc0) on gpa0-gpa4 from boot
   (S3 R1: S2 ran them unfiltered), and the analog/digital switch at `suspend_late` /
   `resume_early` around each s2idle cycle, as 4.9 did per suspend. Both are new on
   hardware (risk R3).

Not armed: S1c. The suspend node stays disabled, and the code refuses to arm both. When the
suspend track merges, S1c must take its mask from the pinctrl mask (sensors-s3.md 2.2).

## 5. Config

`arch/arm64/configs/crownlte-int8.config` is used unchanged. S3 added no option, and
`olddefconfig` on the merged tree reproduces it byte for byte (6ea8e93d).

## 6. Build and tests

Commits on `crownlte-integration-9` (not pushed):

```
d380c0389 Merge crownlte-sensors-s3 (05f3a5c41) into crownlte-integration-9
64a7a324a crownlte: int8 loglimit rule on S3's routine hot-path lines; syscore-safe summary clock
abc4760cf arm64: dts: crownlte integration-9 trial and daily DTBs (S3 delta)
(this doc)
```

- Full Image from a fresh output directory (`make O=/mnt/ssd/int9/out ARCH=arm64 LLVM=-18
  -j4 Image dtbs`, `crownlte-int8.config`): 73 warnings, all in `bcmdhd_101_16` (15
  array-bounds, 9 implicit-fallthrough, 46 macro-redefined, 2 vla, 1
  cast-function-type-strict). That is the same as int7 and int8. Kbuild ran
  `GUARD drivers/sensorhub (s2)`.
- A rebuild with normal flags after W=1 has 0 warnings, and a further `make Image`
  compiles nothing.
- W=1 (forced recompile): 0 warnings, 0 errors in 41 objects: all of
  `drivers/pinctrl/samsung/`, all of `drivers/sensorhub/`, `max77705-ro-battery.o`,
  `acpm_mfd.o`, `samsung-bcm43xx-bt.o`, `drivers/gps/`.
- `scripts/crownlte-shub-guard.sh s2 drivers/sensorhub`: PASS.
- Host tests (each run alone, exit codes checked):

| Test | Result |
|---|---|
| `shub-tlf-test.sh` (S2 + int8) | exit 0, 84 PASS, 0 failures |
| `e9810-eint-test.sh` (S3) | exit 0, 102 checks, 0 failed |
| `shub-s3-model.sh` (S3) | exit 0, 4 PASS |
| `loglimit-test.sh` (int8, new clock shim) | exit 0, PASS |
| `rail-outcome-test.sh` (int8 r2) | exit 0, PASS (864 cases) |

- DTBs: 36 dtc warnings each, the same set as int7/int8. From this tree, the int8 trial and
  daily DTBs rebuild unchanged (7671f820, 4e172c7c). The S3 DTB differs from the S3 branch's
  d2b24001 only by `samsung,shub-s2-report;`.
- Flattened and diffed: int9 trial minus int8 trial, and int9 daily minus int8 daily, are
  each exactly S3's delta over S2: 12 properties (gpa4 `interrupt-parent`/`interrupts`,
  the two arming properties, the `ssp-shub-int-pins` group, the hub `pinctrl-0` and
  `ssp-shub-int-gpios`). Renumbered phandles were resolved; `samsung,shub-usi` points to
  `usi@13ac00c0` in all of them.

## 7. Artifacts

| File | sha256 |
|---|---|
| `/mnt/ssd/int9/ko/arch/arm64/boot/Image` (tree abc4760cf) | fc0686d8b7e96d6175cb26480cda97a75f6cf6c5898b3987903d5ab31a399835 |
| `.../exynos9810-crownlte-romram-v23a-int9.dtb` (trial, packed) | 29d8f9e9caf7bbfa04231e22acab7df0cf1e01f2b9cc2b6e7e7714f699bb0957 |
| `.../exynos9810-crownlte-int9.dtb` (daily, not packed) | 1d8dfdad9173b41466e3ff4555b8b1dc9c62eeb27207c97fcdbce7ddab21735e |
| config = `crownlte-int8.config` | 6ea8e93df4aaa73022fd4145db1754b6e06c7fe4270884a0a7a1e2083f645cda |
| `rom-ram/pack-romram-int9/recovery.img` (68149248 bytes, 0600; loader e9811f3f) | f94ccbc1f86a1985c23faa4c5102c1405c018313e1925a606647e79b11e20cd9 |
| `rom-ram/pack-romram-int9/manifest.json` (0600) | 7cfdd3fff0925c208a16f04ed89089f05593e4effaf2756e30222aaf51adedc7 |

Pack: `/mnt/ssd/int9/pack-int9.sh`, i.e. `rom-ram/src/pack-rom-ram.py
rom-ram/pack-romram-int9 29d8f9e9...` with `KO=/mnt/ssd/int9/ko`, shim bbea9590b, ramdisk
build-36 (4d68ab5e, romram-adb-shub 32396aa), parent a8198be0, restore RECOVERY 8763860c.
Copied to `C:\Users\Patrick\tools\trial-romram-20261104\int9\` with PROVENANCE.txt (sha256
verified). Device data inside: never publish.

## 8. Combined PASS checklist (trial DTB `romram-v23a-int9`, ROM-RAM build-36)

Everything in **integration-8.md section 8** (policy lines with `codec_rail=1 shub_rail=1`;
int7 with C2 not armed; `audio selftest A2: PASS`; `audio selftest A3: PASS ...
ldo34_on=3`; sensors S2: one lhd session, the whole patch in order, ESW:READY, fw
19121600, report resets 0 / timeouts 0, `dumpsys sensorservice` live events), plus
`rail_stats` as in int8-r3's PROVENANCE, plus **S3** (sensors-s3.md section 7):

```
samsung-pinctrl 14050000.pinctrl: exynos9810 EINT filters at boot: gpa0 ... gpa4 ...
samsung-pinctrl 14050000.pinctrl: exynos9810 EINT filters now (0xc0 = digital, as 4.9): gpa0 0xc0c0c0c0/0xc0c0c0c0 ... gpa4 0x....c0c0
samsung-pinctrl 14050000.pinctrl: exynos9810 EINT wake: armed; PMU 0x60c (boot 0x0) is written at system sleep from the wake-enabled EINTs and restored at resume
[SSP_IRQ]: SHUB_INT requested, falling edge, enabled with SSP (irq N)
[SENSOR CORE] ssp_sensor: 10 attributes, 5 factory/test attributes not created (S2 policy)
[SSP]: motor callback registered (setSensorCallback)
wake enabled for irq <h> (gpa1-7): PMU EINT wake mask bit 15        (when lhd opens ttyBCM)
```

- No `irq number for muxed EINTs not found` for 14050000.
- After ESW:READY, `/proc/interrupts` lists `ssp-shub-int`.
- `thermistor_channel_0/1` read plausible degC values.
- s2idle (if Android suspends): each resume logs `EINT filters after resume: ... 0xc0...`
  (the first 32 such lines; then an hourly `crownlte: exynos9810 EINT wake/filter sleep
  lines: N since boot ...` summary). No `ssp ... timeout` storms.
- Absent: `the S1c diagnostic owns PMU 0x60c`, `sleep refused`, `MISMATCH`, `irq 446:
  nobody cared`, any `bounded pd-aud access` line (trial gate), `off NOT confirmed`.

Timeline unchanged from int8: BT self-test 40 s, A2 60-95 s, int7 self-tests 95-109 s,
A3 115 s, shub report 150 s. PID1 restarts at 600 s (build-36); finish by about 570 s.

## 9. Failure signatures

integration-8.md section 9 and sensors-s3.md section 9 apply unchanged. New in int9:

| Log | Meaning |
|---|---|
| `crownlte: exynos9810 EINT wake enable/disable: N since boot ...` | more than 32 wake enables/disables in this boot: routine, now counted (expected after many s2idle cycles) |
| `crownlte: SSP motor state updates: N since boot ...` | a haptic caller exists and vibrates often (6.12 has none yet) |
| (hypothetical) a DTB with the S3 delta but without `samsung,eint-wakeup-mask-offset`, and an `irq 446/447` storm at boot | gpa4 chained parents installed over an EINT the boot loader left unmasked, without the armed probe mask. This is why both int9 DTBs arm it |

## 10. Risks

- R1: S3 is new on hardware in this combination: SHUB_INT/SPI 446/447, digital EINT filters
  from boot, and HOST_REQ wake during s2idle, together with A2/A3 and S2 (int8 R1).
- R2: the daily DTB arms the wake mask (section 4). Its deep-sleep part is inert today. The
  filter switch around s2idle and the boot-time digital filters are 4.9 behaviour but
  untested on 6.12. Wi-Fi/BT host-wake EINTs (int7) now see a digital filter (S3 R1).
- R3: HOST_REQ wakes an s2idle AP whenever the hub raises it (S3 R3). If the hub raised it
  for nothing, the phone would not stay asleep (battery). 4.9 had the same exposure.
- R4: the helper's summary clock is now CLOCK_MONOTONIC (fast accessor). Summaries count awake
  time; suspended time does not advance them. Only the summary timing changes; what is logged
  does not.
- R5: the motor callback has no caller on 6.12 (S3 R6); its limiter is preparatory.
- R6: int8's open items stand: the plain-Lineage sensor trust chain (integration-8.md 10.1),
  Yama scope 2, no real suspend, no ASoC.
- R7: the ramdisk (build-36) contains device data (calibration, MACs): the pack is mode 0600
  on gekko and must never be published.
