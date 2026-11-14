# crownlte integration 8: int7 + audio A3 + sensor hub S2

Branch `crownlte-integration-8` from `crownlte-integration-7` b4ed32146. Build only. This
combination has not run on the phone. Every merged part has passed on hardware on its own
branch:

| Branch | Tip merged | Hardware result of that tip |
|---|---|---|
| `crownlte-integration-7` | b4ed32146 (base) | int7 HW PASS. C2 for LITTLE is not armed in trial DTBs; record page 0xff607000 reserved |
| `crownlte-audio-a3` | b8baaf18d | A2c ABOX DSP boot/pd-aud cycle + A3 CS47L93 codec probe with the LDO34 exact-rail policy: HW PASS 2026-11-14 (`audio-a2*.md`, `audio-a3.md`) |
| `crownlte-sensors-s2` | dd62dd7c2 (contains S1) | lhd + SSP/BBD/ttyBCM, LDO37 exact-rail policy with rate limit + backoff: HW PASS r18 2026-11-14 (`sensors-s2.md`) |

Not included: `crownlte-audio-a4` (Sol-approved, never run), `crownlte-suspend-s1r` (real
sleep not working yet), LITTLE C2.

New in this integration, beyond the merges:
- per-boot "on"/error caps that a runtime path can hit are replaced by the S2 rate limit +
  backoff (`include/soc/samsung/crownlte_backoff.h`): section 2;
- the A2/A3 self-tests and the shub report are DT opt-ins, and the A2 gate has a no-deadline
  mode, so a daily-driver-shaped DTB exists next to the trial DTB: sections 3 and 5;
- r1: routine hot-path log lines are bounded (first N, then debug + hourly summary), and
  the LDO34/LDO37 counters are in `rail_stats` (section 2.3). The daily DTB also turns off
  every int7 self-test and report (section 5). Section 10.1 covers what a plain Lineage
  boot still needs for the sensor hub.

## 1. Merges and conflict resolutions

Commits: `be00bfd02` merges audio-a3 (clean, no conflicts), and `8eb00c97b` merges
sensors-s2. The S2 merge had four conflicts. Each one is resolved as the union of both sides,
and every guard is kept verbatim: the resolution was scripted from `git show HEAD:` and
`git show dd62dd7c2:` and re-checked by diffing against both parents. Against either parent,
only the two shared log lines and their comments changed.

| File | Conflict | Resolution |
|---|---|---|
| `drivers/soc/samsung/acpm/acpm_mfd.c` | A3 added the LDO34 codec-rail code and S2 added the LDO37 shub-rail code at the same places: the seal log line, the policy getter, the request/check/verify functions, and the `exynos_acpm_update_reg()` dispatch | Both kept. The two rails are independent: own mutex (`acpm_mfd_codec_lock` / `acpm_mfd_shub_lock`), own exact matcher (reg 0x6b / 0x6e, mask 0xc0, value 0xc0/0x00), own pre-check and read-back. The A3 off sequence (bounded verified off, recovery off after a failed on, unsafe latch, shutdown close, 20 ms off->on) is untouched. The S2 block sits after the codec block and before the touch block, and the G3D path follows unchanged. The sealed-policy line is now `write policy sealed: ... g3d_rail=%d touch_rails=%d codec_rail=%d shub_rail=%d (TOP/PMIC/other writes always refused)`. `#include <soc/samsung/crownlte_backoff.h>` added (`linux/ktime.h` was already there from A3) |
| `include/soc/samsung/acpm_mfd.h` | define blocks, policy struct, prototypes and `!CONFIG_EXYNOS_ACPM` stubs | Both define sets, `bool codec_rail; bool shub_rail;`, all prototypes and stubs. The policy comment names both rails |
| `drivers/mfd/s2mps18-acpm.c` | header comment, DT property read, probe log line | Both `samsung,codec-rail-update` and `samsung,shub-rail-update` are read into the sealed policy. The probe line ends `..., touch rail requests %s, codec LDO34 requests %s, shub LDO37 requests %s; TOP/PMIC writes refused, no regulators registered` |
| `drivers/soc/samsung/Makefile` | object lists | audio A1/A2/A3 objects and `crownlte-sec-class.o` |

Auto-merged files that both sides touched were checked by hand. `drivers/spi/spi-s3c64xx.c`:
both branches carry the same 8-line hunk, which appears once. `drivers/soc/samsung/Kconfig`:
the A1/A2/A3 entries and `CROWNLTE_SEC_CLASS`. `arch/arm64/boot/dts/exynos/Makefile`: A1
diag DTB only. The touch rails (`touch_rail_check`, LDO35/LDO43) and the G3D rail are
untouched by both branches.

## 2. Per-boot caps replaced by rate limit + backoff (owner rule: no limit ends a function for the rest of the boot)

The whole merged tree was searched for per-boot limits ("per boot", "limit reached",
`*_MAX_ON`, error budgets, "rest of the boot"):

| Cap | Runtime path? | Change |
|---|---|---|
| LDO34 codec rail: at most 4 "on" per boot (`ACPM_MFD_CODEC_MAX_ON`, A3) | yes: every madera runtime resume (100 ms autosuspend) is an "on" | **converted**, see 2.1 |
| BT: "a second expander write transfer error per boot latches unsafe" (`samsung-bcm43xx-bt.c`, int7) | yes: every rfkill block/unblock writes the PCAL6524 | **converted**, see 2.2 |
| Touch LDO35/LDO43: 2 "on" per rail per boot (transport `ACPM_MFD_TOUCH_MAX_ON`, driver `SEC_TS_MAX_POWER_ON`) | no: `sec_ts_power_on()` runs only from `sec_ts_probe()` (first power-up plus one retry power cycle). The driver has no PM ops, no ESD power-cycle and `suppress_bind_attrs`, and probe can only defer before the first power-on (`-EPROBE_DEFER` while the policy is unsealed) | unchanged (as S2 noted) |
| LDO37 shub rail, hub resets | already rate limit + backoff (S2 R13 F4) | unchanged |
| Fault latches, not limits: LDO34 unsafe latch (off not confirmed), BT expander unsafe on a failed or differing validation/readback, A2 SysMMU hold / IRQ hold, MCT-bc "latched unhealthy", LITTLE C2 off after a loss | they fire on proof of an unknown hardware state, not on a count | unchanged (owner: keep the unsafe latch) |
| Log-only caps (`KICK_LOG_MAX` in max77705-ro-battery), boot-time one-shots (cpufreq boot level, A1 HSI2C bring-up) | no | unchanged |

### 2.1 LDO34 codec rail

- `include/soc/samsung/acpm_mfd.h:169-183`: `ACPM_MFD_CODEC_MAX_ON 4` becomes
  `ACPM_MFD_CODEC_ON_BURST 60`, `_ON_WINDOW_MS 60000`, `_ON_BACKOFF_MS 10000`,
  `_ON_BACKOFF_MAX_MS 300000`. The S2 helper is used unchanged: at most 60 "on" per 60 s
  window; the next one is refused for 10 s, doubling to 5 min; each quiet window lowers the
  level by one. The comment at `:131-137` was updated too.
- `drivers/soc/samsung/acpm/acpm_mfd.c:469-474` adds `acpm_mfd_codec_on_rl`.
  `:556-575` (`acpm_mfd_codec_rail_check()`, "on" only, after the vsel/mode and LDO33 checks)
  calls `crownlte_backoff_take()`. A refusal returns `-EBUSY` with nothing sent and logs
  `codec rail val 0xc0 refused: LDO34 on-request backoff, N s left (0x6a=.. 0x6b=..)`
  (ratelimited). When a backoff starts it logs `codec rail: more than 60 LDO34 on-requests
  in 60 s: backing off for N s`. `acpm_mfd_codec_on` stays as a counter of passed "on"
  requests for the A3 report (`ldo34_on=`).
- Parameters: the A3 trial boot needs 3 "on" requests (madera probe 2, self-test 1). With
  madera's 100 ms autosuspend every use after a pause is one "on", so the S2 values (4 per
  60 s) would back audio off during normal use. 60 per minute only stops a runaway
  resume/suspend loop, which then gets at most about 1 cycle/s on average (host-tested,
  section 6).
- Kept as they were: the precheck (vsel 0x28, mode 00/11, LDO33 0xec), read-back, the 20 ms
  off->on gap (before the precheck, so it also applies before a refused one), every off
  bounded and verified (offs never count), the recovery off after a failed on, the unsafe
  latch (`-EPERM` for every later "on"), the shutdown close (`-ESHUTDOWN`), the per-request
  `codec rail update ...` log line and the self-test check `on_count == on_before + 1`.
- `drivers/soc/samsung/exynos9810-audio-a3.c:136-163` (`a3_dcvdd_enable()`), daily-driver
  follow-up: runtime PM latches `runtime_error` for any resume error except `-EAGAIN`/`-EBUSY`
  (`rpm_callback()`). After that, every later `pm_runtime_get` of the codec fails, so audio
  would end for the rest of the boot. So:
  - the backoff refusal stays `-EBUSY` and is logged ratelimited;
  - an "on" that failed on a read or on the request, and whose off the transport
    confirmed, now returns `-EAGAIN`, so the next use retries through the rate limit;
  - a policy refusal (`-EPERM`: unexpected register state, or an earlier unconfirmed off),
    `-ESHUTDOWN` and the unsafe latch keep their error (and the unsafe path still calls
    `a3_fail_trial()`).
- Kconfig help, the A3 file header and the "registered" probe line now name the rate limit
  (`... on requests at most 60 per 60 s then backoff`).

### 2.2 BT expander write transfer errors

`drivers/misc/samsung-bcm43xx-bt.c:75-85` adds `BT_XFER_ERR_BURST 1`, `_WINDOW_MS 600000`,
`_BACKOFF_MS 30000` and `_BACKOFF_MAX_MS 300000`, plus `struct crownlte_backoff xfer_rl` (set
up in probe, `:1372`). In `bt_reg_on_set()`, `:462-467` refuses with `-EBUSY` while
`crownlte_backoff_left()` > 0, before any read or write (log ratelimited:
`expander writes held back after write transfer errors: N s left`). `:484-501` counts every
transfer error with `crownlte_backoff_take()`: the first one in 10 min is tolerated (as
before), and the next one holds writes back for 30 s, doubling to 5 min (log:
`expander: N write transfer errors this boot, more than 1 in 600 s: writes held back for N s`).
After the hold, a validated power-off recovers from UNKNOWN, as the first tolerated error
did before. Each failed transfer is still followed by the read-only validation of every
non-volatile register (bit 7 masked), and a failed or differing validation or readback still
latches `expander UNSAFE` for the boot. That latch protects NFC VEN, the wireless-charging
enable and the DP switch on the same expander. `write_errors` stays as a statistics counter.

`include/soc/samsung/crownlte_backoff.h:68-77` adds `crownlte_backoff_left()`, a pure peek
that changes nothing (host-tested). The existing `crownlte_backoff_take()` is unchanged.

### 2.3 Hot-path logging (r1, 860834d5d)

A daily driver must not log a line per codec power cycle, rfkill toggle or sensor enable:
the kernel log would lose everything useful within hours once ASoC playback exists. The
new `include/soc/samsung/crownlte_loglimit.h` handles this. A routine, successful event
is logged at its usual level for the first N events of the boot, then at debug level
(`pr_debug`/`dev_dbg`; `CONFIG_DYNAMIC_DEBUG` is off, so those are compiled out). At the
first quiet event, one summary line is printed at info:
`crownlte: <name>: <n> since boot (the first N logged, later ones at debug level; this
summary at most hourly)`. After that it repeats at most once per hour, and only while
events keep coming. The helper is lock-free (atomics). Failures, refusals, backoffs and
faults never go through it: every one of them is still logged as before. This is the
scheme the G3D power domain already used (`XG_PD_VERBOSE`).

| Line (event) | N | Where |
|---|---|---|
| `ACPM-MFD: codec rail update ...` (LDO34 on/off; `ret != 0` always logged) | 16 | `acpm_mfd.c:883` |
| `ACPM-MFD: codec rail: LDO34 on waits N us` | 16 | `acpm_mfd.c:528` |
| `ACPM-MFD: shub rail update ...` (LDO37; `ret != 0` always) | 16 | `acpm_mfd.c:906` |
| BT `power on` / `power off` from ON (a power off from UNKNOWN or the bootloader state is always logged) | 16 | `samsung-bcm43xx-bt.c:84`, `:603`, `:649` |
| `GPS_PWR_EN := N (userspace ...)` (refusals always) | 16 | `sec_gps_bcm47531.c:59`, `:82`, `:97` |
| `[SSP] set_mcu_power: ...` (`ret != 0` always) | 16 | `crownlte_shub_s2.c:237`, `:283` |
| 4.9 `[SSP], delay ...` / `[SSP] batch ...` per HAL enable/batch (failures always) | 64 | `ssp_sysfs.c:149`, `:970` |
| 4.9 `bbd_control : <cmd>` | 64 | `bbdpl/bbd.c:984` |
| 4.9 `report_meta_data` (flush) / thermistor conversion | 32 / 32 | `ssp_iio.c:136`, `:493` |
| 4.9 sensorhub library dumps (later ones are not even formatted) / list events | 64 / 32 | `ssp_sensorhub.c:37`, `:389` |
| 4.9 `[SSP_BAT] read batch data` / `report start/finish` | 32 / 32 | `ssp_data.c:636`, `:651` |

The 4.9 SSP 5 s debug dump (`debug_work_func`, `print_sensordata`) was already silent
(`ssp_dbg`, `SSP_DBG 0`). Every PASS line of the trial (section 8) falls within the first N
of a trial boot.

On-demand counters: `/sys/devices/platform/s2mps18-pmic/rail_stats` (read-only, 0444;
`s2mps18-acpm.c:498-521`, `exynos_acpm_mfd_rail_stats()` at `acpm_mfd.c:812`):

```
codec LDO34: on N off N failed N backoff N refused N unconfirmed 0|1 closed 0|1
shub LDO37: on N off N failed N backoff N refused N
```

The counters are updated under each rail's mutex (`acpm_mfd.c:881`, `:904`): `backoff` = a
`-EBUSY` refusal, `refused` = `-EPERM`/`-ESHUTDOWN`, `failed` = any other error. Host test
`tools/testing/crownlte/loglimit-test.sh` covers the first N, the summary at the first
quiet event, at most one summary per hour (one per hour over 10 h of per-minute events),
and no summary without events. It passes. A mutation that drops the hourly check fails it
(6 failures, 10605 summaries).

## 3. Trial diagnostics behind DT opt-ins

| Diagnostic | Opt-in | Without it |
|---|---|---|
| A2 ABOX boot test ("audio selftest A2:", 60 s) and the 700 s CL0 watchdog deadline | `/abox-a2`: `samsung,abox-a2-deadline-ms` + `samsung,abox-a2-selftest-ms` (as before; one without the other is refused) | **no-deadline gate** (below) |
| A3 codec self-test ("audio selftest A3:", 115 s) | `/audio-a3`: `samsung,audio-a3-selftest-ms` (as before; out of range: probe error as before) | `audio A3 self-test not armed (no samsung,audio-a3-selftest-ms): idle` (`exynos9810-audio-a3.c:553-557`, probe -ENODEV) |
| S2 passive report (150 s) | `sensorhub@0`: `samsung,shub-s2-report` (**new**, added to `exynos9810-crownlte-romram-shub-s2.dtsi`, so every S2 DTB keeps its report) | `[SSP] shub s2: report: not armed (no samsung,shub-s2-report)` (`crownlte_shub_s2.c:1213-1221`). The IIO record checks and their per-device lines still run at probe |

**No-deadline A2 gate** (`exynos9810-abox-a2.c:405-425`, `:446-460`, `a2_wdt_state_ok()` `:275`, `a2_wdt_live()` `:318`): a gate node with
neither property installs no deadline and starts no hrtimer. It waits for the guarded CL0
watchdog (`-EPROBE_DEFER` until `s3c2410wdt_crownlte_state()` has one), then
`a2_wdt_verify()` requires the watchdog enabled with the reset enabled, not stopped, and its
counter moving. The deadline condition is dropped only in this mode (`a2_wdt_state_ok()`,
`a2_wdt_live()`). The pd-aud check and the five AUD clocks are unchanged. The guard then
passes with `audio A2 guard: no-deadline gate, CL0 watchdog running with reset, pd-aud on,
AUD clocks held: allowed at N ms`. Because the watchdog runs with the reset enabled, the
final stops (A2 stuck DSP / unproven pd-aud, A3 unconfirmed LDO34 off) still end the boot in
a full-SoC reset. The ABOX boot-test node refuses to probe under this gate
(`:1987-1991`, -ENODEV, nothing mapped or allocated). The daily DTB also disables that node.
With both properties present, every line and check of the trial gate is unchanged.

## 4. Config: `arch/arm64/configs/crownlte-int8.config`

Made from `crownlte-int7.config` + `crownlte_audio_a3.fragment` (new: the audio branches
only carried a full config, so the fragment is their delta, commented) +
`crownlte_shub_s1.fragment` + `crownlte_shub_s2.fragment`, then olddefconfig. Diff vs int7
(`CONFIG_` lines that are set):

```
+CONFIG_EXYNOS9810_ABOX_A2=y        audio A2 gate / ABOX boot test
+CONFIG_EXYNOS9810_AUDIO_A3=y       LDO34 DCVDD regulator + A3 self-test
+CONFIG_MFD_MADERA=y  +CONFIG_MFD_MADERA_SPI=y  +CONFIG_MFD_CS47L92=y
+CONFIG_MADERA_IRQ=y  +CONFIG_PINCTRL_MADERA=y  +CONFIG_PINCTRL_CS47L92=y  +CONFIG_GENERIC_PINCONF=y
+CONFIG_REGULATOR=y  +CONFIG_REGULATOR_FIXED_VOLTAGE=y  +CONFIG_LINEAR_RANGES=y
+CONFIG_REGMAP_SPI=y  +CONFIG_REGMAP_IRQ=y
+CONFIG_SPI=y  +CONFIG_SPI_MASTER=y  +CONFIG_SPI_S3C64XX=y     (both: USI01 codec, spi20 hub)
+CONFIG_CROWNLTE_SEC_CLASS=y  +CONFIG_CROWNLTE_GPS_BCM47531=y
+CONFIG_SENSORS_SSP_BBD=y  +CONFIG_IIO_BUFFER=y  +CONFIG_IIO_KFIFO_BUF=y  +CONFIG_IIO_SSP_LEGACY_LAYOUT=y
+CONFIG_SECURITY_YAMA=y
+CONFIG_NET_VENDOR_ADI=y            (default y once SPI is on; selects nothing)
```

No `CONFIG_` line of int7 is lost or changed. The set of added lines is exactly the union of
(crownlte-audio-a3.config - int7) and (crownlte-shub-s2.config - int7) (checked with
comm). The `# ... is not set` additions are the new SPI/IIO driver prompts, all off
(`SPI_SPIDEV`, `SOUND`, `SENSORS_SSP_BBD_S1`, `EXYNOS9810_AUDIO_A1` off).

## 5. DT

`exynos9810-crownlte-romram-v23a-int8.dts` (trial):

```
#include "exynos9810-crownlte-romram-v23a-int7.dts"
#include "exynos9810-crownlte-romram-audio-a2.dtsi"   (A2 gate 700 s deadline, test at 60 s)
#include "exynos9810-crownlte-romram-audio-a3.dtsi"   (LDO34 policy, DCVDD, USI01 SPI, CS47L93, A3 at 115 s)
#include "exynos9810-crownlte-romram-shub-s2.dtsi"    (spi20, hub, GPS_PWR_EN, LDO37 policy, report)
C2 NOT armed: c2-boot-cpus, c2-arm-delay-ms, trial token deleted; memory-region (0xff607000) kept
```

Checked on the flattened DTBs (dtc -s, then compared by node path and property). Against
int7, the int8 trial DTB differs by exactly the union of the int7-audio-a3 delta (113
properties) and the int7-shub-s2 delta (92). The only other differences are `model` and the
phandle numbers, and all 10 renumbered phandle properties resolve to the same nodes. In
this tree, the int7-audio-a3 DTB is byte-identical to the hardware-passed one (2cde5160) and
the int7 DTB to int7's (55c7e4ef). The int7-shub-s2 DTB differs from r18's (9a2447f6) only by
`samsung,shub-s2-report;`.

`exynos9810-crownlte-int8.dts` (daily-driver shaped) = the trial DTB with exactly these
differences:

```
/abox-a2:                 - samsung,abox-a2-deadline-ms, - samsung,abox-a2-selftest-ms  (no-deadline gate)
/soc@0/abox@17c50000:     status = "disabled"   (the A2 boot-test node; nothing else uses it)
/audio-a3:                - samsung,audio-a3-selftest-ms
/spi@13ac0000/sensorhub@0: - samsung,shub-s2-report
model
```

Same hardware otherwise: the gate holds the AUD clocks, the ABOX SysMMU probes (guarded,
runtime-suspended, no master), and the LDO34 DCVDD regulator, USI01 SPI and CS47L93 probe as
in the trial. The S2 hub, LDO37/GPS_PWR_EN and C2 settings are as in the trial (not armed,
page reserved).

r1 (3b3934b8f): no self-test or diagnostic report runs on a daily boot. The int7 ones are
DT opt-ins too, and the daily DTB removes each of them. The trial DTB keeps them all
(still 7671f820):

| Node | Property removed | What it ran (all read-only one-shots) |
|---|---|---|
| `/soc@0/timer@10040000` | `samsung,mct-bc-report` | MCT broadcast report at 86 s |
| `/soc@0/adc@14230000` | `samsung,adc-selftest-ms` | exynos_adc self-test |
| `/soc@0/display-handover@16030000` | `samsung,display-selftest` | test pattern held 10 s at 108 s |
| `.../i2c@104b0000/touchscreen@48` | `samsung,touch-selftest` | sec_ts report |
| `.../i2c@14360000/battery-monitor@36` | `samsung,selftest-ms`, `samsung,adc-selftest-ms` | max77705 fuel-gauge and ADC self-tests |
| `.../i2c@14350000/pmic-diagnostic@60` | `status = "disabled"` (the node is only the diagnostic) | s2dos05 snapshots at 1-120 s, incl. a clear-on-read IRQ read |
| `/s2mps18-pmic` | `samsung,pmic-selftest` | S2MPS18 report at 106 s |
| `/acpm-tmu` | `samsung,tmu-selftest` | TMU self-test |
| `/cpufreq` | `samsung,perf-report-ms` | EAS/perf report at 60 s |
| `/input-booster` | `samsung,booster-selftest-ms` | booster self-test at 95 s |
| `/bluetooth` | `samsung,bt-selftest`, `-ms`, `-no-power` | BT no-power self-test at 40 s |

Each driver was checked: without the property it only skips the scheduled work (probe and
function unchanged). Kept, because they are functional and not diagnostics:
`crownlte,read-only-diagnostic` on UFS (the read-only mode), the `diagnostic-restart` node
(the emergency path of the A2/A3 guards), and the panel `fault-display-brightness(-at-ms)`
and `panel-recovery-at-ms` (display brightness and recovery fixes). Flattened and diffed,
the daily DTB (4e172c7c) differs from the trial DTB by exactly these 11 nodes, the 5 A2/A3/S2
opt-outs above and `model`.

Build: `KSRC=/mnt/ssd/int8/src KO=/mnt/ssd/int8/out rom-ram/src/build-dtb.sh <dts> <dtb>`.

## 6. Build and tests

Commits on `crownlte-integration-8` (not pushed):

```
be00bfd02 Merge crownlte-audio-a3 (b8baaf18d) into crownlte-integration-8
8eb00c97b Merge crownlte-sensors-s2 (dd62dd7c2) into crownlte-integration-8
16ec71f51 crownlte: per-boot caps -> rate limit + backoff (LDO34 codec rail, BT expander)
3a6a41219 crownlte audio A2/A3, shub S2: trial diagnostics behind DT opt-ins
e973d607c arm64: dts/configs: crownlte integration-8 trial and daily DTBs, int8 config
1b8e1a0e0 Documentation: crownlte integration-8
860834d5d crownlte: bounded routine logging on hot paths, LDO34/LDO37 rail counters   (r1)
3b3934b8f arm64: dts: crownlte int8 daily DTB: int7 self-tests and reports off        (r1)
(this doc, r1)
```

r1 build (incremental on the same output directory): 51 objects recompiled, 0 warnings.
`bcmdhd_101_16` was not touched, so its 73 warnings from the full build stand. W=1: 0
warnings in 37 objects (`acpm_mfd.o`, `s2mps18-acpm.o`, `samsung-bcm43xx-bt.o`,
`drivers/gps/`, all of `drivers/sensorhub/`). The guard (s2) passes, and a further
`make Image` compiles nothing. Host tests: `shub-tlf-test.sh` 84 PASS, 0 failures;
`loglimit-test.sh` PASS.

`make O=/mnt/ssd/int8/out ARCH=arm64 LLVM=-18 -j4 Image dtbs` with `crownlte-int8.config`
(fresh output directory): 73 warnings, all in `bcmdhd_101_16` (15 array-bounds, 9
implicit-fallthrough, 46 macro-redefined, 2 vla, 1 cast-function-type-strict). That is the
same count and the same kinds as int7 and audio-a3, with 0 elsewhere. Kbuild ran
`GUARD drivers/sensorhub (s2)`, and `scripts/crownlte-shub-guard.sh s2 drivers/sensorhub`
exits 0. A second `make Image` on the committed tree compiles nothing.

W=1, 0 warnings in 47 objects: `acpm_mfd.o`, `s2mps18-acpm.o`, `exynos9810-abox-a2.o`,
`exynos9810-audio-a3.o`, `samsung-bcm43xx-bt.o`, everything under `drivers/sensorhub/`
(incl. `crownlte_shub_s2.o`, `ssp_dev.o`), `drivers/gps/`, `industrialio-buffer.o`,
`madera-core.o`, `exynos-iommu.o`, `spi-s3c64xx.o`, `i2c-exynos5.o`, `exynos-usi.o`,
`crownlte-sec-class.o`, `sec_ts_y771.o`.

DTBs (`rom-ram/src/build-dtb.sh`): 36 dtc warnings, all phandle-cell checks of the v23a
base. int7, the int8 trial and the int8 daily DTB give the same 36 (diffed); there are no
new ones. (r0 of this doc said "only the panel-reset-gpios warning"; that was wrong, from
reading only the last line.) From this tree, `romram-v23a-int7` rebuilds to int7's 55c7e4ef and
`romram-v23a-int7-audio-a3` to the hardware-passed 2cde5160 (byte for byte).

Host tests (`tools/testing/crownlte/shub-tlf-test.sh`, as in sensors-s2.md, on the merged
tree): **84 PASS, 0 failures, exit 0**. That is every S2 case (82) plus two new ones:
- `int8 LDO34 backoff` (72 steps). A codec resume every 1.5 s for a day: never refused.
  Typing bursts (50 resumes in 10 s, every minute, for 2 h): never refused. A runaway loop
  every 130 ms for 2 h: it backs off, never waits more than 5 min, and an "on" gets through
  at least every 5 min (1680 allowed, 53705 refused). After 40 min quiet: base backoff
  10 s. `crownlte_backoff_left()` reports the time left and does not change the state.
- `int8 BT xfer backoff` (57 steps). One error per hour for a day: never held back. Two
  errors 1 min apart: 30 s hold, then writes again. A dead bus (error every 2 s for 1 h):
  holds capped at 5 min, a write attempt at least every 5 min, and never held back for the
  rest of the boot.

## 7. Artifacts (gekko)

**r3 (current)**, tree 1856be6cb (code), KO `/mnt/ssd/int8/ko-r3`, pack script
`/mnt/ssd/int8/pack-int8-r3.sh` (same packer, shim, ramdisk, parent and restore). Trial
DTB 7671f820, daily DTB 4e172c7c and config 6ea8e93d are unchanged.

| File | sha256 |
|---|---|
| `/mnt/ssd/int8/ko-r3/arch/arm64/boot/Image` | aa8b599748bd5259ea92642cae6e490892e40a2a2f4a362fb86fc1460f83b525 |
| `rom-ram/pack-romram-int8-r3/recovery.img` (68149248 bytes, 0600; loader 16ec0133) | c941935fb18578c5c56f62413721bf3824b4db14f2cae6024eff5a04dbdacd10 |
| `rom-ram/pack-romram-int8-r3/manifest.json` (0600) | 3e1b0e8f033c3a390172dc8010da96c8dd6b00bbe08e486e2996a3d4f59ad1bf |

Copied to `C:\Users\Patrick\tools\trial-romram-20261104\int8-r3\` with PROVENANCE.txt
(sha256 verified). The r2 `int8-r2\recovery.img` on the PC was deleted after that check.

**r2** (superseded), tree 57e42155e (code), KO `/mnt/ssd/int8/ko-r2`, pack script
`/mnt/ssd/int8/pack-int8-r2.sh` (same packer, shim, ramdisk, parent and restore):

| File | sha256 |
|---|---|
| `/mnt/ssd/int8/ko-r2/arch/arm64/boot/Image` | 6a63ebe315e5e83e8b2017b400ac1c45914e79b9776c12034c71444c97542bc2 |
| `.../exynos9810-crownlte-romram-v23a-int8.dtb` (trial, unchanged since r0) | 7671f82013dbd07d72c8634b73a3ca6ca79a667cbc4c19f79a60569ac16d8b5f |
| `.../exynos9810-crownlte-int8.dtb` (daily, unchanged since r1, not packed) | 4e172c7c6dc6ab9c7bcf97cde9a3dedcc514d90077cb3e1b8bc4cc6a0c33fbb8 |
| config (unchanged) | 6ea8e93df4aaa73022fd4145db1754b6e06c7fe4270884a0a7a1e2083f645cda |
| `rom-ram/pack-romram-int8-r2/recovery.img` (68149248 bytes, 0600; loader f552d466) | ef5af84f029f8ceb77858ceec46aa52a5c7ca95c87c2701a1fb1bc8f7013e535 |
| `rom-ram/pack-romram-int8-r2/manifest.json` (0600) | da988d52a94ac3bada2d9b5c8393b15a6d83ba9f687066cafe36ee96389de873 |

Copied to `C:\Users\Patrick\tools\trial-romram-20261104\int8-r2\` with PROVENANCE.txt
(sha256 verified). The r1 `int8-r1\recovery.img` on the PC was deleted after that check.

**r1** (superseded), tree 3b3934b8f (code), KO `/mnt/ssd/int8/ko-r1`, pack script
`/mnt/ssd/int8/pack-int8-r1.sh` (same packer, shim, ramdisk, parent and restore as r0):

| File | sha256 |
|---|---|
| `/mnt/ssd/int8/ko-r1/arch/arm64/boot/Image` | f1ea32c5aaca9d34db966c466143b1e18c624fce450d10765fda5c4b267700d3 |
| `.../exynos9810-crownlte-romram-v23a-int8.dtb` (trial, unchanged from r0) | 7671f82013dbd07d72c8634b73a3ca6ca79a667cbc4c19f79a60569ac16d8b5f |
| `.../exynos9810-crownlte-int8.dtb` (daily, not packed) | 4e172c7c6dc6ab9c7bcf97cde9a3dedcc514d90077cb3e1b8bc4cc6a0c33fbb8 |
| config (unchanged) | 6ea8e93df4aaa73022fd4145db1754b6e06c7fe4270884a0a7a1e2083f645cda |
| `rom-ram/pack-romram-int8-r1/recovery.img` (68149248 bytes, 0600; loader 0a5bd6d0) | 8dc170f043e8a33bef3662b603d9b84d5fc147516b7ca7ad4b415b658cd13a77 |
| `rom-ram/pack-romram-int8-r1/manifest.json` (0600) | 9469eef7e3b9752c7c03bf9bdf081f34330ca7da3a3f5b59d0e218bb06100cc1 |

Copied to `C:\Users\Patrick\tools\trial-romram-20261104\int8-r1\` with PROVENANCE.txt
(sha256 verified). The r0 `int8\recovery.img` on the PC was deleted after that check. r0
stays on gekko (`pack-romram-int8`).

**r0** (superseded):

| File | sha256 |
|---|---|
| `/mnt/ssd/int8/ko/arch/arm64/boot/Image` (e973d607c; banner `Linux version 6.12.93-crownlte-diag+`) | 52fcb9e16df539c8bc74025930b9856bb7a19007ad9a77fd369128ff5e188b89 |
| `/mnt/ssd/int8/ko/arch/arm64/boot/dts/exynos/exynos9810-crownlte-romram-v23a-int8.dtb` (trial) | 7671f82013dbd07d72c8634b73a3ca6ca79a667cbc4c19f79a60569ac16d8b5f |
| `/mnt/ssd/int8/ko/arch/arm64/boot/dts/exynos/exynos9810-crownlte-int8.dtb` (daily-driver shaped, not packed) | 5ee6a5ee59e466ece95ab20df20616879a1751f5191dcbdb019e30ddb3c1eeb1 |
| `arch/arm64/configs/crownlte-int8.config` (= `/mnt/ssd/int8/ko/config`) | 6ea8e93df4aaa73022fd4145db1754b6e06c7fe4270884a0a7a1e2083f645cda |
| `rom-ram/pack-romram-int8/recovery.img` (68149248 bytes, mode 0600) | c38bd04620e679de95a599cae22273e080397b40792ca1f60f33b10c792bbb78 |
| `rom-ram/pack-romram-int8/manifest.json` (0600) | 5a2a631a17a6169d305ff5921a52ed9c7e258890c952170cb6caeaa4b5277398 |
| `rom-ram/pack-romram-int8/PROVENANCE.txt` (0600) | bfc12788380833c422c90dce8ac730ba2d69db5dbc67172e89464adbc0f21fb0 |

Pack: `/mnt/ssd/int8/pack-int8.sh` runs `rom-ram/src/pack-rom-ram.py rom-ram/pack-romram-int8
7671f820...` with `KO=/mnt/ssd/int8/ko`, `DTB_NAME=exynos9810-crownlte-romram-v23a-int8.dtb`,
`SHIM=bbea9590b`, and `RAMDISK=rom-ram/build-36/diagnostic-initramfs.cpio.gz` (4d68ab5e,
romram-adb-shub 32396aa). The loader is 0ce56a44, parent a8198be0, restore RECOVERY 8763860c.
Copied to `C:\Users\Patrick\tools\trial-romram-20261104\int8\` (recovery.img, manifest.json,
PROVENANCE.txt; sha256 verified after the copy). The ramdisk holds device data (MACs,
sensor calibration): never publish.

Ramdisk check (build-32 vs build-36): `templates/`, the sanitized vendor/vintf payload,
`init.diag.rc`, `efs-ro.sh`, `cmdline-extra`, `deadline_seconds`, the ueventd.rc and audio
rc manifest entries, and the partition/`selinux_setup` handoff are identical. So `/vendor`
and ueventd's `/vendor/firmware` fallback (A2's firmware) come up as with build-32, and the
timers are the same (restart 600 s, container SIGKILL 575 s, ROM start refused after
540 s, backstop 630 s; no 120 s restart). build-33..36 add only the lhd/lhd.conf pins,
the efs-ro calibration feed, the trusted-lhd identity handover, setup-task authorisation and
Yama `ptrace_scope` 2. Under scope 2, debuggerd's crash_dump may not attach to a crashing
audioserver or audio HAL (no tombstone). That is not a PASS item in int8. **Audio needs
nothing that build-36 lacks.**

## 8. Combined PASS checklist (trial DTB `romram-v23a-int8`, ROM-RAM build-36)

Standard ROM-RAM trial (`run-trial.sh <dir> 630`, romram-capture, romram-adb; Lineage
starts after the START frame; read-only except the HAL enables). Timeline: BT self-test
40 s, A2 60-95 s, int7 self-tests 95-109 s, A3 115 s, shub report 150 s. The build-36 PID1
restart deadline is 600 s (container SIGKILL 575 s), before the A2 watchdog deadline at
700 s. Run every check before 570 s. Build-36 is identical to build-32 for everything audio
uses (templates, `/vendor` mount, ueventd firmware fallback, vendor manifest, timers). It
adds the lhd pins, the efs-ro calibration feed and Yama `ptrace_scope` 2 before Android.

**Boot / policy**

```
ACPM-MFD: write policy sealed: rtc_reg_mask=... g3d_rail=1 touch_rails=1 codec_rail=1 shub_rail=1 (TOP/PMIC/other writes always refused)
s2mps18-acpm s2mps18-pmic: S2MPS18 chip id ... touch rail requests allowed, codec LDO34 requests allowed, shub LDO37 requests allowed; TOP/PMIC writes refused, no regulators registered
```

**int7** (integration-7.md section 8 B-E, int6 lines): BT probe and `bt selftest: ...
RESULT PASS-NOPOWER` at 40 s (or `SKIP userspace owns BT`); Bluetooth STATE_ON with the
real address; Wi-Fi scan on both bands with `field-spanning write` count 0; Wi-Fi off/on
with BT ON; S0 driver inert; display/SysMMU, perf/EAS, `booster selftest: PASS (3/3)`, TEE
inert, adc/battery/pmic (`latch=on rtc-write=off`)/touch/tmu/s2dos05 lines. **C2 not
armed** (replaces int7 8.A): `LITTLE C2 disabled (WFI only)`, the probe-time `C2 quarantine
marker at 0x00000000ff607000: clear` is fine; **absent**: `C2 boot arming`, `C2 armed for`,
`C2 session` writes, `trial token`, any local-timer line.

**Audio** (audio-a3.md section 8):

```
exynos9810-abox-a2 abox-a2: audio A2 gate open: watchdog deadline 700000 ms, self-test at ~60000 ms on CPU1
exynos9810-codec-dcvdd codec-dcvdd: audio A2 guard: watchdog deadline 700000 ms armed, pd-aud on, AUD clocks held: allowed at N ms
exynos9810-codec-dcvdd codec-dcvdd: codec rails at probe: L33CTRL 0x6a=0xec (1.8 V on) L34CTRL 0x6b=0x28 (1.2 V off)
exynos9810-codec-dcvdd codec-dcvdd: codec DCVDD vdd_codec_1p2 (S2MPS18 LDO34, fixed 1.2 V) registered: ... on requests at most 60 per 60 s then backoff
ACPM-MFD: codec rail update reg=0x6b val=0xc0 mask=0xc0 0x6a=0xec 0x6b 0x28 -> 0xe8 from ...: 0      (x2 at probe on hardware)
madera spi2.0: CS47L93 silicon revision 1
ACPM-MFD: codec rail update reg=0x6b val=0x00 mask=0xc0 0x6a=0xec 0x6b 0xe8 -> 0x28 from ...: 0
exynos9810-audio-a3 audio-a3: audio A3 self-test armed for ~115000 ms (...)
audio selftest A2: PASS boots=2 version=CRL0 ... faults=0 sinks=0 fw_faults=0 ... pd_cycles=1 dsp=off(...)
audio selftest A3: before: L33 0x6a=0xec L34 0x6b=0x28 runtime suspended, LDO34 on requests so far 2
audio selftest A3: PASS dcvdd=on->off l33=0xec l34=0x28/0xe8/0x28 id=0x6371 rev=1 outputs=off ldo34_on=3 rail_unconfirmed=0 resumed=1 suspended_after=1
```

(audio-a3.md section 8 still shows `so far 1`. The r3/r4 hardware runs had 2 "on"
requests in the madera probe, hence `ldo34_on=3`.) **Absent**: `codec rail ... refused`,
`LDO34 on-request backoff`, `backing off`, `ACPM-MFD: refused`, `disabled (bypass)` on
17e00000.sysmmu, any MAX98512/`hsi2c@108c0000` line.

**Sensor hub S2** (sensors-s2.md section 6), in order:
- boot: `GPS_PWR_EN driven 0 (standby)`, `shub s2: bus ok: sw_conf=0x2 ...`,
  `[SSPBBD]: Probe OK`, `bbd: patch sha256 ok (5568dff0...0537, 851283 bytes ...)`, the 26
  `iio ... ok` lines, `ssp_probe - probe success!`, `shub pin ... lhd ... ok`, `lhd.conf
  ... ok`, `efs-ro: 21 files, sha ok`, `kernel cal fed 2 of 2, import sealed`,
  `ptrace_scope := 2 errno=0, reads 2`, `setup task authorised by global pid 1`,
  `trusted lhd identity set by PID1`;
- lhd: `shub rail update reg=0x6e val=0xc0 ... 0x2c -> 0xec ...: 0`, `GPS_PWR_EN := 1
  (userspace, via claimant shub-s2)`, **one** `session 1 started for lhd pid <P>` (no
  `session 2`); `bbd_control`, `ttyBCM`, `bbd_patch` and `bbd_sensor` opens `ok`;
  `patch window rpc id 5: 455 frames, 416013 data bytes; 455 followed the pinned blob ...
  blob offset 416468 of 416468: the whole patch, in order`; `ESW:READY`; `Sensors of MCU
  are ready!`; `MCU Firm Rev : New = 19121600`;
- 150 s: `report: iio devices 26 (static mismatch 0) ... (bytes_per_datum mismatch 0)`,
  `report: hub state up, fw 19121600, resets 0, timeouts 0, ...`,
  `report: mcu_power 1, GPS_PWR_EN 1`;
- adb: `getprop init.svc.lhd` running; `mcu_rev` `BR0119121600,BR0119121600`;
  `mcu_power`/`GPS_PWR_EN` `1 1`; `/dev/ssp_data_injection` absent; `dumpsys
  sensorservice` lists LSM6DSL acc/gyro, AK09918, LPS22H, TMD4906 light/prox and the fused
  sensors, with **live events** (|a| ~ 9.8 at rest, light and prox react);
- absent: `ttyBCM TX refused`, `SSI frame refused`, `open ... refused` for lhd, `hub reset
  request`, `backing off`, WARN/BUG/lockdep, `bytes_per_datum mismatch`. `ttyBCM TX audit`
  lines are expected (record the ids).

**Combined**: no WARN/BUG/lockdep splat, no `hard LOCKUP`/rcu stall. Every
`codec rail update` and `shub rail update` line ends `: 0`. The last codec line after the A3
self-test is `val=0x00 ... 0x6b 0xe8 -> 0x28 ...: 0`, and `ldo34_on=3` matches the number of
`val=0xc0` codec lines. The only PMIC update lines are for 0x6b, 0x6e and the touch rails at
probe (`touch rail update`).

## 9. Failure signatures (new in int8; the per-part tables of integration-7.md 8,
audio-a3.md 9 and sensors-s2.md 7 apply unchanged)

| Log | Meaning |
|---|---|
| `write policy sealed: ... codec_rail=0` or `shub_rail=0` | wrong DTB (the trial DTB sets both) |
| `codec rail: more than 60 LDO34 on-requests in 60 s: backing off for N s` / `codec rail val 0xc0 refused: LDO34 on-request backoff, N s left` | something resumes the codec in a loop (nothing should in int8: no ASoC). The rail stays off for the backoff; never permanent. Find the resumer |
| `LDO34 on: on-request backoff, nothing sent` (r2; r1: `LDO34 on refused by the on-request backoff (nothing sent)`) | the regulator side of the line above |
| `LDO34 on failed: <err> (failed, rail confirmed off by the transport), returning -11`, then madera `Failed to enable DCVDD: -11` | a transient ACPM failure on an "on" (also a transport `-EBUSY` since r2); the codec stays suspended and the next use retries (no runtime error latched) |
| `LDO34 on|off: <err> (off NOT confirmed), unsafe latch 1: off is not confirmed`, then `audio selftest A3: ... ending this boot via the watchdog` | r2: any request result with the latch set, whatever the errno (Sol R1-S1) | final stop |
| `audio selftest A2: bounded pd-aud access "<what>" on CPU<n> not finished after <ms> ms: ending this boot via the watchdog` | r2, no-deadline gate only: a CMU_AUD/SysMMU access section did not return (bus stall) | CL0 watchdog final stop, else diagnostic restart, else orderly reboot |
| `bounded pd-aud access "<what>" finished after its timeout fired` | the section returned just after the timeout acted | the boot is ending anyway |
| `expander: N write transfer errors this boot, more than 1 in 600 s: writes held back for N s` / `expander writes held back after write transfer errors` | repeated I2C errors on the BT expander bus; BT power changes refused (-EBUSY) for the hold, then work again; `expander UNSAFE` would still mean a failed validation |
| `audio A2 gate open (no-deadline gate)` / `audio A2 guard: no-deadline gate` in a trial | the daily DTB was packed instead of the trial DTB |
| `audio A3 self-test not armed` / `report: not armed (no samsung,shub-s2-report)` in a trial | same |
| `audio A2 refused (samsung,abox-a2-selftest-ms missing or out of range)` | only one of the two gate properties present (a hand-edited DTB) |
| `CL0 watchdog no longer running with the reset enabled: refused` | no-deadline gate, but someone stopped the watchdog: guarded audio stays down |

## 10. The daily-driver DTB

`exynos9810-crownlte-int8.dtb` is built and checked but **not packed and not tested**. Its
first boot is itself a trial: the no-deadline gate has never run on hardware. Its PASS:
`audio A2 gate open (no-deadline gate): no watchdog deadline, no ABOX boot test; CL0
watchdog running with reset`, `audio A2 guard: no-deadline gate, ... allowed`, the codec
probe lines as in the trial, `audio A3 self-test not armed`, `report: not armed`, no
`selftest A2:`/`A3:` lines, no `deadline` line from the A2 gate, and the boot survives past
700 s. Since r1 it also has none of the int7 lines `bt selftest:`, `adc selftest`, `display
selftest`, `touch selftest:`, `pmic selftest`, `tmu selftest`, `perf report:`, `booster
selftest`, `s2dos05-diag:`, the MCT `report:` line, or the fuel-gauge self-test.

## 10.1 Before daily use

Missing, so that int8 can be the BOOT kernel of a plain Lineage boot:

1. **Sensor hub trust chain**: below. Without it the hub fails closed: every lhd open is
   refused with `no trusted lhd identity from the setup task`. Sensors and GNSS stay off,
   and nothing is powered.
2. Real system suspend (crownlte-suspend-s1r, not included); C2 for LITTLE.
3. Audio output: no ASoC/amps yet (A4 and later).
4. The daily DTB's first boot is itself a trial: the no-deadline A2 gate and the int8
   combination have not run on hardware.

### The S2 trust chain on a plain boot: what the ROM-RAM PID1 does today

The S2 kernel (`crownlte_shub_s2.c`) only lets lhd reach the hub when all of these hold:

| Kernel check | Set by (ROM-RAM build-36 PID1) | File |
|---|---|---|
| `kernel.yama.ptrace_scope` >= 2 at `setup_task`, at every hub open and on every I/O | build-36 `init.c:851-873`, before Android starts | `crownlte_shub_s2.c:412`, `:461`, `:712`, `:801` |
| `<spi20.0>/setup_task`: written once by **global pid 1**, naming a thread-group leader **other than pid 1** (`nr <= 1` is `-EINVAL`) | the real init names its CLONE_NEWPID ROM child, which later execs Android init | `:445-508` (`nr <= 1` at `:465`) |
| `trusted_lhd` = `"<maj>:<min> <ino>"` of `/vendor/bin/hw/lhd`, written once by the setup task, after PID1 hashed lhd and lhd.conf against the pins (G6) | build-36 `romram.h:741` `rr_shub_trust()` | `:928-954` |
| lhd's euid is gps, its executable matches that dev:ino on a read-only mount, its `real_parent` is the setup task, it is not traced | Android init starts lhd (class main) | `:708-725`, `s2_parent_is_setup()` `:528` |
| `efs_cal/{gyro_cal_data,calibration_data,baro_delta,hw_offset}`: write-once imports by the setup task, then `efs_cal/seal` | PID1 from the read-only RAM `/efs` copy | `:1037-1104` |

### Minimal design for a plain boot (proposal only, not implemented in r1)

On a plain boot, Android init is global pid 1 and the parent of lhd. So the simplest correct
setup task is **init itself**. Everything else can then be done by init `.rc` commands,
which init executes as pid 1. No first-stage init change and no boot-image ramdisk change
is needed.

Kernel (one small change, in `crownlte_shub_s2.c`):
- K1: `setup_task` accepts `self` (or `1`) from global pid 1 and records init's own
  `task_tgid()`. It stays write-once, still requires `ptrace_scope >= 2` at the write, and
  still allows no other writer. `s2_parent_is_setup()` then holds for lhd as started by init.
  The ROM-RAM form (a child's pid) stays as it is. Nothing else in the kernel changes:
  `trusted_lhd`, the cal imports and `seal` already accept any authorised setup task.

Userspace (an `init.crownlte.shub.rc` plus one static helper; ships in the Lineage device
tree, e.g. `/vendor/etc/init/` and `/vendor/bin/`, labelled by the device sepolicy):

```
on early-init                                   # before any service: G-ptrace
    write /proc/sys/kernel/yama/ptrace_scope 2
    write /sys/bus/spi/devices/spi20.0/setup_task self          # K1

on post-fs                                      # /vendor and /mnt/vendor/efs are mounted
    # G6: pins checked outside the kernel (the S2 guard forbids kernel file I/O)
    exec_start crownlte_shub_pins               # oneshot helper, see below
    # G9: only after the helper vouched for the pinned lhd
on property:vendor.crownlte.shub.pins=ok
    write /sys/bus/spi/devices/spi20.0/trusted_lhd ${vendor.crownlte.shub.lhd_id}
    copy /mnt/vendor/efs/FactoryApp/gyro_cal_data /sys/bus/spi/devices/spi20.0/efs_cal/gyro_cal_data
    copy /mnt/vendor/efs/FactoryApp/baro_delta /sys/bus/spi/devices/spi20.0/efs_cal/baro_delta
    # (calibration_data, hw_offset only if present; a missing file just stays unimported)
    write /sys/bus/spi/devices/spi20.0/efs_cal/seal 1
```

- `crownlte_shub_pins` (oneshot, root, its own SELinux domain, read-only access to
  `/vendor/bin/hw/lhd` and `/vendor/etc/sensor/lhd.conf`): sha256 of both against the pins
  compiled into it (b31c1080..., 19a120f1...). It checks that `/vendor` is mounted
  read-only, then `stat()`s lhd and sets `vendor.crownlte.shub.lhd_id = "<maj>:<min> <ino>"`
  and `vendor.crownlte.shub.pins=ok`. On any mismatch it sets nothing, so trusted_lhd is
  never written and the hub fails closed, as with ROM-RAM. Only this helper's domain may
  set the two properties (property_contexts + sepolicy).
- Every write is still done by pid 1, so the kernel's "setup task only" rule holds. init
  runs `exec_start` synchronously, before `class_start main`, so lhd cannot start before the
  identity is set. If it did, it would only be refused and retry.
- The `copy` commands read the real `/mnt/vendor/efs` (mounted by Lineage), not a RAM copy.
  The kernel still keeps the hub's calibration updates in RAM only. Persisting a
  recalibration back to `/efs`, as 4.9 did, is a separate later decision.
- SELinux (enforcing on Lineage): init needs write access to the new sysfs nodes
  (`genfscon` labels for `setup_task`, `trusted_lhd`, `efs_cal/*`) and to
  `proc_security`-labelled `yama/ptrace_scope`. The helper domain needs read on
  `vendor_file`/the lhd exec type and `set_prop` on its own property type. The 4.9 vendor
  policy already labels the hub nodes lhd uses (same names).

Alternatives considered: (a) a first-stage `/init` shim in the boot ramdisk, the ROM-RAM
PID1 approach. It keeps all checks in one C program, but it must mount `/vendor` and `/efs`
itself before Android's first stage, and it is a much larger change to the boot path.
(b) The kernel resolves `/vendor/bin/hw/lhd` by path (`kern_path`, no content read) and
drops the hash pin. That is simpler, but G6 then rests only on `/vendor` being read-only
or verity-protected. Recommendation: K1 + rc + helper, as above.

Owner decisions needed: where it ships (device tree vs an overlay), and whether Yama scope
2 is acceptable on a daily phone (risk R10).

## 11. Risks

- R1: never run in this combination. New at run time: the codec SPI (USI01) and the hub
  SPI (USI_CHUB00) together, two exact-rail policies in one sealed policy (separate locks,
  separate registers: no shared state but `acpm_mfd_send_update()` and the IPC channel),
  A2's DSP boot while lhd downloads the patch (60-95 s vs lhd start), and S2 with the A2
  700 s deadline armed.
- R2: the LDO34 change replaces a hardware-validated per-boot limit with a rate limit
  whose values (60/60 s, 10 s -> 5 min) are new. They come from madera's 100 ms autosuspend,
  not from a measurement. An int8 boot makes only 3 "on" requests, so on hardware this boot
  exercises only the take path, not a backoff.
- R3: the `-EAGAIN` mapping in `a3_dcvdd_enable()` changes the madera resume error a
  transient ACPM failure reports. A retry storm is bounded by the rate limit and each "on"
  keeps its recovery off. A failure inside madera after DCVDD came on (boot wait, cache sync)
  is madera's own error and can still latch `runtime_error`. That is out of scope here (A4
  owns madera's resume path).
- R4: the BT change lets the expander be written again after repeated transfer errors that
  the read-only validation passed. The validation compares every non-volatile register with
  the probe baseline (bit 7 masked) before any later write, and any difference still latches
  UNSAFE. The new risk is extra I2C traffic on a flaky bus, bounded to one attempt per hold.
- R5 (r2, Sol R1-S2): no-deadline gate. Every pd-aud access section it allows is
  bounded (section 12.2). The timeout runs on another CPU and ends in the final stop. The
  hard-lockup detector (`hardlockup_panic` = 1, int7) is a second layer for a CPU stalled
  with interrupts off. Residual risks:
  - The 5 s gate clock bound could trip falsely if a clock lock is held more than 5 s by
    another driver at boot. That would be a reset, not a hang.
  - Sections not bounded: the domain-free path (under spinlocks; needs a domain, so a
    master, and none exists in the daily DTB) and root-initiated debugfs reads of CMU_AUD
    clock rates (`clk_summary`).
  - Not hardware-tested.
- R6 (resolved in r1): the int7 self-tests are off in the daily DTB (section 5). Residual:
  the daily DTB is the only DTB with all of them off, so the "skip" path of each driver is
  new on hardware (it only skips scheduling a work item).
- R7 (resolved in r1): routine on/off lines are bounded (section 2.3). Residual: after
  the first N, a routine success is visible only as a count (`rail_stats`, the hourly
  summary), not as a line. A misbehaving consumer shows up as a high count, or as
  backoff/refusal lines, which always print.
- R9: sensors on a plain Lineage boot stay off (fail closed) until the trust chain of
  section 10.1 exists. That needs K1 (kernel) and the rc/helper/sepolicy (userspace).
- R10: Yama `ptrace_scope` 2 on a daily phone. Only CAP_SYS_PTRACE holders can attach.
  debuggerd's `crash_dump` may then get no tombstones or backtraces for crashing apps or
  daemons. `simpleperf`, `heapprofd` and app debugging (`run-as`/jdwp native) are
  affected. S2 requires it (Sol R3 #1). An alternative to weigh is scope 1 plus the
  kernel's own non-dumpable lhd check, which is a Sol-reviewed design change and not part
  of this round.
- R11 (r2, Sol R1-S1): the A3 regulator now decides on the transport's outcome. Two
  results changed error code from r1: a transport `-EBUSY` on an "on", and a precheck
  read that failed with `-EPERM`. Both are now FAILED and return `-EAGAIN`, so runtime
  PM retries them. Both are transient with the rail confirmed off; r1 returned
  `-EBUSY`/`-EPERM`.
- R8: build-36 ramdisk contains device data (calibration, MACs): the pack is mode 0600 on
  gekko and must never be published.

## 12. Sol R1 on eeb93b35b (r2)

### 12.1 R1-S1: LDO34/LDO37 requests report an outcome (ed24a5f07)

`-EBUSY` was both the "on" backoff refusal and an ACPM channel/transport failure
(`acpm_mfd_send_update()`, the precheck reads). That includes an "on" whose off
recovery then failed. `a3_dcvdd_enable()` returned early on `-EBUSY` before its
unsafe-latch check. Fix:

- `include/soc/samsung/acpm_mfd_rail.h` (new, pure, host-tested):
  - `enum acpm_mfd_rail_outcome` (`:21`): OK, BACKOFF (nothing sent), REFUSED (policy,
    nothing sent), FAILED (LDO34: rail confirmed off), UNSAFE (latched).
  - The precheck kinds: OK, READ_FAILED, DENIED, BACKOFF.
  - `acpm_mfd_rail_classify()` (`:47`): the latch first. BACKOFF only for a backoff
    precheck with nothing sent.
  - `a3_dcvdd_decide()` (`:79`): the latch first, even after a success (an idempotent
    stop). Then BACKOFF returns `-EBUSY`, a failed "on" `-EAGAIN`, and REFUSED the
    policy's error. The errno alone never decides.
- `acpm_mfd.c`:
  - The prechecks set their kind (`:627`, `:759`), and the off loop stops on DENIED, not
    on `-EPERM` (`:681`).
  - `acpm_mfd_update()` (`:852`) records what it did (refused early, sent at `:879`,
    `:896`, `:933`, and the latch), then classifies (`:910`, `:939`).
  - `exynos_acpm_mfd_rail_update()` (`:992`) returns the outcome through an
    out-parameter. `exynos_acpm_update_reg()` (`:986`) is unchanged for every other caller.
  - `rail_stats` counts by outcome (`:484`): a transport `-EBUSY` is "failed".
- `exynos9810-audio-a3.c`: enable/disable (`:169`, `:177`) go through
  `a3_dcvdd_result()` (`:141`), which logs per outcome and calls `a3_fail_trial()`
  whenever the decision says so.

Audit of every LDO34/LDO37 caller:

| Caller | Decides on | Result |
|---|---|---|
| A3 `a3_dcvdd_enable/disable` | was the errno, before the latch | fixed (above) |
| A3 `a3_dcvdd_shutdown` | logs only; the reboot is under way, rail closed | outcome passed, unchanged |
| A3 self-test | no rail request of its own (runtime resume -> the regulator above); reads L33/L34 | ok |
| S2 `crownlte_shub_s2_mcu_power_set()` | the L37 read-back before and after (`shub_power_link_step()`); the errno only goes back to lhd's `mcu_power` write | no ambiguity; unchanged |
| S1 self-test (`crownlte_shub_selftest.c`) | - | not built in int8 (`SENSORS_SSP_BBD_S1` off) |
| touch (`sec_ts`), G3D (`cal-if`) | own paths, no backoff | unaffected |

Host test `tools/testing/crownlte/rail-outcome-test.sh` runs 864 combinations (on/off ×
refused early × precheck kind × sent × 9 errnos × latch before/now) against 4 invariants:
- the latch always stops;
- BACKOFF only for a backoff precheck with nothing sent, never a transport `-EBUSY`;
- no stop without the latch;
- backoff and a failed "on" return transient errnos.

It passes. The r1 rule, modelled in the test, misses the latch in 64 combinations,
including the Sol case: a transport `-EBUSY` with a failed recovery. A mutation without
the latch check fails 320.

### 12.2 R1-S2: bounded pd-aud sections under the no-deadline gate (3e6149504)

With no deadline, a CMU_AUD or SysMMU access that stalls on one CPU while the others pet
the watchdog was unbounded. `exynos9810_abox_a2_bound_begin()`/`_end()` (header
`exynos9810-abox-a2.h:46`, code `exynos9810-abox-a2.c:348-420`) fix this:
- `begin()` takes the hotplug read lock (before the pin, never while pinned), pins the
  caller (`migrate_disable()`) and queues a delayed work on another online CPU.
- `end()` unpins, then moves the state ARMED -> DONE with one `cmpxchg`, then cancels the
  work synchronously.
- The work moves ARMED -> FIRED with the same `cmpxchg`, or does nothing. So it never acts
  after a completed section, and `end()` after a firing only logs.
- On firing it runs the existing final stop: CL0 watchdog stop, else the diagnostic
  restart from an unbound work (not the per-CPU worker: it takes the hotplug lock), else
  an orderly reboot.
- There is no boot-lifetime deadline, and both calls are no-ops with the trial gate.

Bounded sections:

| Section | Bound | Where |
|---|---|---|
| A2 gate AUD clock setup (rate reads, AUDIF rate, two enables; may sleep on clock locks) | 5 s | `a2_gate_clocks()` `exynos9810-abox-a2.c:485`, call `:604` |
| ABOX SysMMU probe: state-check reads, version reads | 1 s each | `exynos-iommu.c:1118`, `:1159` |
| ABOX SysMMU runtime suspend/resume register writes | 1 s each | `exynos-iommu.c:1250`, `:1270` |
| ABOX SysMMU detach/attach under `rpm_lock` | 1 s each | `exynos-iommu.c:1422`, `:1486` |

Runtime-PM cycles cannot trip a bound falsely. Each bound covers only the register
section, microseconds long, never a wait. The daily DTB has no ABOX master, so the SysMMU
never runtime-resumes there. The gate's clock section runs once, at probe. The
domain-free path, under spinlocks, is not bounded; it needs a domain, so a master
(R5).

### 12.3 R1-S3: batch log failure rule (57e42155e)

`ssp_sysfs.c:975`: the line is now always logged when `(batch.timeout && ret <= 0)`.
That is exactly when `ssp_batch_ioctl()` returns `-EINVAL`: `send_instruction()` FAIL is
0. Without a batch timeout the function always returns 0, because `ret` stays 0 on a
plain delay change, which is a success. So the condition is not a plain `ret <= 0`, which
would put every successful delay change at info.

Audit of the other limiter call sites:
- `enable_sensor()` uses `ret <= 0`, the function's own failure rule.
- acpm_mfd codec/shub and `set_mcu_power` log any errno != 0.
- BT power and `GPS_PWR_EN` use the limiter only on the success path.
- `bbd_control`, meta, thermistor, library dumps/list, batch read/report carry no result;
  their failures log separately at err.

### 12.4 Build and tests (r2)

- W=1, forced recompile of the 6 changed C files (`acpm_mfd.c`, `exynos9810-audio-a3.c`,
  `exynos9810-abox-a2.c`, `exynos-iommu.c`, `ssp_sysfs.c`, `s2mps18-acpm.c`): 0 warnings,
  0 errors.
- Objects that only include the changed headers also recompiled. Two of them, `cal-if.c`
  (`-Wmissing-prototypes`) and the Mali vendor `mali_kbase_ctx_sched.c`
  (`-Wunused-but-set-variable`), fail W=1 with errors that were already there; neither
  file has changed since int7.
- Image: incremental, 48 objects, 0 warnings. A further `make` compiles nothing.
- The S2 guard passes. Host tests: `shub-tlf-test.sh` 84 PASS, `loglimit-test.sh` PASS,
  `rail-outcome-test.sh` PASS.

### 12.5 Sol R2-S1: end() waits for the timeout worker (r3, 1856be6cb)

`exynos9810-abox-a2.c`. Before r3, if the timeout worker won the `cmpxchg` and was
preempted before it read the slot, `end()` returned. A failing SysMMU probe could then
free its devm slot while the worker still read it. Now:
- The worker copies `what`/`ms`/`cpu` before the `cmpxchg` (`:360`) and never touches
  the slot afterwards.
- `end()` calls `cancel_delayed_work_sync()` in the FIRED branch too (`:429`), so the
  worker has finished before the caller can free or reuse the slot.
- `begin()` never re-arms a FIRED slot (`:395`).

The wait cannot deadlock with the final stop. The worker only takes the watchdog
spinlock and queues the restart on its own static unbound work, which nothing waits for.
The stop still runs to completion. W=1 is clean, the guard passes, and the host tests
pass (84 + loglimit + rail-outcome).
