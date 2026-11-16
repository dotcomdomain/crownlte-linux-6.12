# crownlte integration 14

Branch `crownlte-integration-14` from integration-13 r1 `d25685abe`, worktree `/mnt/ssd/int14`.
**Build only; not run on the phone.** Six Sol-approved branches merged; ramdisk build-38 (build-37
plus the usb.rc overlay of int13-fix section 4).

## 1. Merge table

| # | Branch | Tip | Base | Brings | Merge commit | Conflicts |
|---|---|---|---|---|---|---|
| 1 | crownlte-int13-fix | f162cb5f5 | int13 | battery 0x66 owner, NFC bus pin group (DT), charger kick = 4.9 policy, dt-bus-check, kick49 model | 2e0c8e388 | none |
| 2 | crownlte-hw-7 | e3d2e898b | int13-fix r1 c03158a65 | NFC self-test with the FIRM wake (`crownlte-sec-nfc.c`, `crownlte-sec-nfc-seq.h`) | 248095066 | none: its own changes touch nothing int13-fix changed after r1 |
| 3 | crownlte-eff-2 | a4d93afb9 | int13 | real s2idle (`samsung,s2idle`), MUIC path-switch poll fixes, sx9320 debug work | 4ec72af34 | `max77705-typec-model/model.c` (below) |
| 4 | crownlte-hw-6 | 22e89e758 | int13 | touch LP + wake gestures (`samsung,hw6-touch-lp`), grip fail-safe | fa259dd94 | none |
| 5 | crownlte-sleep-3 | f7f5ff4bb | int13 | D-PHY reset select, readiness gate, breadcrumbs, bounded display fallback; `sleep3.dtsi` | bbf11f97e | none |
| 6 | crownlte-audio-a6 | 40eabf4af | int13 | Star-Madera card fix; `SND_DYNAMIC_MINORS` | 3ba6117c8 | none |

Integration commits: `b1a9d6ae2` the four int14 DTBs, `c08d2636c` `crownlte-int14.config`,
`d50eb797d` the `cal_dfs_set_rate_restore()` declaration (W=1), `921c6d31f` the refusal model
(section 2.1), and this document.

**Shared files, merged by git:**
- `exynos9810-max77705-muic.c`: eff-2's poll fixes with int13-fix/hw-7's 0x66 owner routing;
- `crownlte-sx9320.c`: eff-2's debug work only while the grip is enabled, with hw-6's fail-safe;
- `exynos9810-sleep.c` / `.h`: hw-6's runtime wake bit (`exynos9810_sleep_wake_require()`) with
  sleep-3's display-domain veto;
- `max77705-ro-battery.c`, `crownlte-max77705-pmic.c` / `.h`, `i2c-exynos5.c`, `hw5-nfc.dtsi`,
  `dt-bus-check.py`: int13-fix and hw-7, one history.

**The one conflict:** `tools/testing/crownlte/max77705-typec-model/model.c`. Both sides add new code at
the same place: int13-fix the 0x66 owner shim and `owner_late`, eff-2 `path_poll` and `path_sleep`.
Both are kept. The model compiles the merged MUIC driver and passes all 15 scenarios plus 20000
storms, with the owner and on the raw 0x66 path.

## 2. Integration points

### 2.1 sleep-3 display and hw-6 touch: screen state and bounded refusals

- **Screen state.** hw-6 follows sleep-2's display notifier. sleep-3 does not change the notifier
  API (`exynos9810_display_register_notifier()` still delivers the current state).
  - `dp_notify(OFF)` ends every screen off, including a failed one: the display is then FAILED,
    dark.
  - `dp_notify(ON)` follows only a successful screen on.
- **Wake bits.** hw-6's runtime wake bit joins sleep-1's 0x60c required bits through
  `exynos9810_sleep_wake_require()`. sleep-3 does not touch that path. `hw6-order-check` (lock
  order, S2 refusal, S5, S7) passes on the merged sources.
- **Refusals.** Each side refuses at most 2 system suspends, then falls back:
  - touch (`sec_ts_pm_suspend()`): SENSE_OFF, no wake, until the screen on;
  - display (`dp_suspend()`): the `display-domain-on` veto, and s2idle with the domain on.

  Each suspend attempt is aborted by at most one of them; the device order decides which is asked
  first.
- **Model** (`tools/testing/crownlte/int14-refusal-model.{c,sh}`). It runs the real decisions of
  both model headers and the drivers' bookkeeping, both device orders, touch faults (none, broken,
  flapping, random × 2000 seeds), the display stuck or not, and s2idle forced or not:
  - touch IC consistently broken or fine, display domain stuck: **at most 4 refused suspends in a
    row (2 + 2)**, a suspend by the 5th attempt;
  - **flapping touch IC** (low power established on some attempts only), touch first: an attempt
    touch accepts resets its count (hw-6 design: established = fine), even when the display then
    aborts that attempt. The display aborts at most 2, so **at most 8 in a row (2 + 1 + 2 + 1 + 2)**,
    a suspend by the 9th attempt;
  - deep is never attempted in the display fallback, and s2idle goes ahead with the domain on;
  - mutations caught: touch never falls back, display never falls back, fallback without the deep
    veto (all unbounded).

  The combined bound was finite in every case: 4, or 8 with a flapping IC. **r1 (Sol R1-S1)
  makes it 4 in every case:** touch has two refusals per screen-off interval, and an accepted
  attempt no longer refills them (section 11).

### 2.2 sleep-3 fallback and eff-2 real s2idle

- **eff-2's s2idle** uses CPU states only: C2 on the armed big cores, WFI-S2I elsewhere, with the
  tick frozen. It has no SoC power mode, so every power domain stays powered. That is what
  sleep-3's fallback relies on: s2idle with pd-dpu on, readiness and the aclk reference intact, and
  SysMMUs that keep translating when DMA is busy.
- **Timers.** sleep-3 parks its retry work across s2idle and arms nothing. With eff-2, timers do
  not run while frozen anyway.
- **Trial history.** sleep-3 was developed and trialled on eff2-r2 (int13 + eff-2).
- **Veto list.** It merged cleanly (append-only ABI): sleep-3 appends `E9810_VETO_DISPLAY_DOMAIN`,
  and the refusal list is unchanged. `e9810-sleep-test`: 142 checks, 0 failures.

### 2.3 int13-fix battery and the display notifier

- **Subscription.** The battery safety timer subscribes to the same notifier. The API and the
  events are unchanged by sleep-3 (2.1).
- **Effect on the timer.** Screen on: the timer stands still. Screen off, or a FAILED (dark)
  display: it runs. No display power control (`-ENODEV`): unknown, treated as on.
- **Test.** kick49: 30 scenarios and 1.65 million random polls, 0 mismatches; mutants 30 of 30.

### 2.4 audio-a6 and int10 audio suspend

- **Scope.** audio-a6 changes `star-a5.c`, `madera.c`, `extcon-madera.c` and the Kconfig, plus
  `SND_DYNAMIC_MINORS=y` and `SND_MAX_CARDS=32`. No other branch touches audio.
- **Device nodes.** With dynamic minors the `/dev/snd/*` names are unchanged; only the minor
  numbers move.
- **Models.** int10's audio suspend model (`audio-pm-model`) passes with its 6 mutations;
  `a6-cap-model` passes; A5b r2 and r3 pass.
- **Hardware history.** In eff2-r2, int10's `audio selftest PM: PASS` already ran with the A5
  card failing; A6 fixes the card registration (audio-a6.md).

## 3. DTBs

| DTB | Composition | sha256 |
|---|---|---|
| `exynos9810-crownlte-int14` (daily) | int13 daily + `samsung,s2idle` + `hw6-touch-lp.dtsi` + `sleep3.dtsi` | `6fa4750ef05befb505a57b294a4007fea72ed0680515a9f33a26f364c8348c0a` |
| `exynos9810-crownlte-romram-v23a-int14` (trial) | int13 trial + the same three | `514105d5b847f9ec4eadc288e093d37e68e5eec5218e0c8ba1da2cfa10cb5856` |
| `exynos9810-crownlte-romram-v23a-int14-rtc` | int14 trial + int13-rtc's delta (S-RTC) | `beee64ba1a1f96c4cc1fde969efe1716756852047e2e4f2af9669e04db43fe8a` |
| `exynos9810-crownlte-romram-v23a-int14-nfcbl` | int14 trial + `hw5-nfc-bl.dtsi` (G-NFC-BL, owner-approved) | `d67a590293b724165da6c2adb7777aee0c984d4b9cf44301a681927d3c1f267c` |

- **int13-fix's DT change is in.** int13's DTBs, rebuilt in this tree, are byte-identical to
  int13-fix's: daily `d319d3ba`, trial `649e5717`, `-rtc` `a7de7290`, `-nfcbl` `f032e10d`. hw-7 and
  audio-a6 have no DT change.
- **Phandle-aware flattened check** (`/mnt/ssd/int14-tools/i14check.py`, int13's method; expected =
  base + every part's delta):
  - daily: 11 properties differ from int13, 11 expected from eff-2, hw-6 and sleep-3; **0
    mismatches**, 0 part conflicts;
  - trial: 11 and 11, **0**;
  - `-rtc`: 9 and 9, **0**;
  - `-nfcbl`: 1 and 1, **0**.
- **dt-bus-check** on the four: **0 findings**.
- **dtc warnings:** the same 34 as the int13 counterparts (thermal-zone phandle cells), nothing new.
- **Switches** in all four: `s2idle`, `hw6-touch-lp`, `dpu-breadcrumb`, `charger-wdt-kick` (as
  int13), `touch-follow-display`. `nfc-selftest` in the trials only.

**Owner gates** (the DT property of every named gate, scanned):

| Gate | daily | trial | -rtc | -nfcbl |
|---|---|---|---|---|
| S-RTC (`rtc-wake-alarm`) | closed | closed | **open** | closed |
| G-NFC-BL (`g-nfc-bl-armed`) | **open** (r6) | closed | closed | **open** |
| G-CHG-RESTART (`charger-wdt-restart`) | **open** (r4) | **open** (r4) | **open** (r4) | **open** (r4) |
| G-NFC-FW, G-NFC-PWR, G-SD, G-OTG, G-USBC-IRQ, G-HAPTIC, G-LED | closed | closed | closed | closed |
| S2-PANEL-RAIL, S2-TOUCH-RAIL | not implemented (no property) | | | |

## 4. Config

`crownlte-int14.config` = `crownlte-int13.config` plus audio-a6's two lines (the same file as
`crownlte-audio-a6.config`); r2 adds `CONFIG_LOG_BUF_SHIFT=19` (section 12). It is stable under
olddefconfig, sha256 `de8e1bb66c77bb1d0d43b79cac2576e7700ad255216a35a361bebd3e16cca3a4` (r0/r1:
`29ab86cf...`, without the log buffer line). The other branches build with int13's config (hw-6's
is identical to it).

```
3207c3207,3208
< # CONFIG_SND_DYNAMIC_MINORS is not set
---
> CONFIG_SND_DYNAMIC_MINORS=y
> CONFIG_SND_MAX_CARDS=32
```

## 5. Build and host tests

- **W=1: 0 warnings, 0 errors** on all 19 C files the merge changed:
  - `clk-exynos9810-composite.c`, `cpuidle-exynos9810.c`, `extcon-madera.c`, `i2c-exynos5.c`,
    `crownlte-sx9320.c`, `sec_ts_y771.c`, `exynos-iommu.c`, `crownlte-sec-nfc.c`;
  - `max77705-ro-battery.c`, `cal-clk-status.c`, `cal-if.c`, `crownlte-max77705-pmic.c`,
    `exynos9810-max77705-muic.c`, `exynos9810-sleep.c`;
  - `decon_drv.c`, `dpu_breadcrumb.c`, `dpu_power.c`, `madera.c`, `star-a5.c`.

  `cal-if.c` had a pre-existing vendor `-Wmissing-prototypes` error, also present in int13 and noted
  by sleep-3: `d50eb797d` adds the declaration (no caller, no behaviour change).
- **Image:** the full build is rc 0 with 73 warnings, all in vendor bcmdhd (int13: the same 73).
  The rebuild after `d50eb797d` has 0 warnings, and a re-make compiles nothing.
- **Guard:** `crownlte-shub-guard s2` rc 0.
- **Host suite** (`/mnt/ssd/int14-tools/tests-i14.sh`): every entry rc 0.

| Test | Result |
|---|---|
| shub-tlf, e9810-eint, shub-s3, loglimit, rail-outcome | PASS (84 tlf lines; 102 eint; 864 rail cases) |
| e9810-sleep-test (sleep-3, hw-6, eff-2 merged) | 142 checks, 0 failures |
| display-model-test (sleep-3) | 8375575 checks, 0 failures |
| panel-brt, gen_mdnie | 198/0; tables identical to the tree |
| sec-nfc-bl (hw-5) / sec-nfc-seq (hw-7) | 52534941/0 / 3616527/0 |
| touch-lp-model-test (hw-6, against sleep-3's display model header) | 6265012 checks, 0 failures |
| hw6-order-check | 0 failures |
| cal-clk-status-test (sleep-3) | 200022 checks, 0 failures (rerun after `d50eb797d`) |
| int14-refusal-model (new, 2.1) | 72108 checks, 0 failures; 3 mutations caught |
| audio-pm-model (int10) + 6 mutations / a6-cap-model / A5b r2, r3 | PASS / PASS / 15497/0, 34267/0 |
| max77705 typec model (hw-4, int13-fix owner, eff-2 poll) | 15 scenarios + 20000 storms PASS, with the owner and raw |
| kick49 (int13-fix) / kick49-mutants | 30 scenarios + 1650000 polls, 0 mismatches / 30 of 30 |
| dt-bus-check | 4 DTBs, 0 findings |

## 6. Ramdisk build-38 (the usb.rc overlay)

int13-fix section 4 proposed it. It was cheap, so it is included:
- **Branch:** `romram-adb-audio-usbrc` `4299c8c` in the rom-ram source, on build-37's
  `romram-adb-audio` `38f4528`.
- **Rule:** `gen_payload.py` comments out every `write /sys/kernel/config/usb_gadget/g1/UDC` in
  `/vendor/etc/init/init.samsungexynos9810.usb.rc` (42 lines) and the 3 `android_usb` writes of the
  `sys.usb.ffs.ready=1 && sys.usb.config=adb` action.
  - The section headers stay, so no command moves to another trigger. `setprop sys.usb.state` and
    the g1 ID writes stay.
  - The generator stops if the file has no g1 UDC write left to disarm.
- **Build options:** build-37's, from its log: `ADB=1 ADB_ROOT=1`, its adb key,
  `EFS_RO_DIR=/mnt/ssd/a5/efs-ro-a5`, `SHUB_S2=1`, `AUDIO_A5=1`, deadline 600.
- **Result:** host test PASS. 155 manifest entries, replacements 8 -> 9. Against build-37 only
  three things differ:
  - the manifest line of the original (still verified by its sha256 `412b667f...`, now
    `replace:`);
  - one `R` line for the sanitized copy (`efbb5513...`);
  - the payload id and the report.

  Every other payload file is byte-identical.
- **Artifact:** `rom-ram/build-38/diagnostic-initramfs.cpio.gz` sha256
  `0fcaaa6c2d126c2f0dc2975654a5a4825268ed3ea6cc6dee67700d2d0ed88764`.
- **USB scope (r1, Sol R1-S2):**
  - **Kept:** PID1's gadget `crownlte_diag` on `10c00000.dwc3`, with ACM (the serial log, interfaces
    0/1) and NCM (interfaces 2/3), and adb over TCP on that NCM link (`ADB=1`).
  - **Not given:** Android's own USB functions through its configfs gadget g1, that is MTP, PTP,
    MIDI, USB tethering and adb over FunctionFS. g1 cannot bind while PID1 owns the only UDC; that
    was already so with build-37, where every g1 write failed with EBUSY. The overlay only removes
    those failing writes and the race for a re-created UDC; it does not add or take away a USB
    function.
  - **Charging control:** unaffected. Charging and the cable type go through the MAX77705 MUIC and
    charger, not the gadget.
  - **ROM-RAM only:** the overlay is part of the ROM-in-RAM ramdisk generator and is bind-mounted
    over the vendor rc only in that boot. The installed vendor partition and a normal boot are
    untouched.

## 7. Packs

- **Kernel:** KO `/mnt/ssd/int14-tools/ko`, Image
  `19d7ce862081cdeaf1f94567fa548429f050b9cfa0c03f0427ef906078306717`, config `29ab86cf...`.
- **Pack inputs:** shim `bbea9590ba9bf57c673cee723e4e6817c08cdea7`, ramdisk build-38, parent
  `a8198be0`, restore RECOVERY `8763860c`. Each recovery.img is 68149248 bytes.

| Pack | recovery.img sha256 | manifest.json sha256 | loader |
|---|---|---|---|
| `rom-ram/pack-romram-int14` | `12e1c02ef319b8c0570909e6558e9ee8a1535cdcc1ae6565ebab7451228954af` | `330f2b71d249b084e3b30ebab6de2b08fddd68f46cce609de777a01ec5683915` | `1360023e...` |
| `rom-ram/pack-romram-int14-rtc` | `f415a68f772576423a25fd0e0c055486487b2b4021c2e53dbf8a1ca2cc15b4e0` | `0601b0e5bdc85adf8ff91879269d118b6239257df8c59f4815b9b211807b9175` | `74ae1f18...` |
| `rom-ram/pack-romram-int14-nfcbl` | `05096920908a07f55bf87fd588551545ffc97544a01f07a9de5ee3e14292d232` | `12eb9807a38505545571c8549fe37f3cfe8c515eb9c1420c886556c59c358027` | `0915f5af...` |

PC: `trial-romram-20261104\int14\`, `\int14-rtc\`, `\int14-nfcbl\`, each with `SHA256SUMS` and
`PROVENANCE.txt`. The packs contain device data: do not publish.

## 8. Combined trial checklist (`int14` pack, unless noted)

1. **Display** (sleep-3): the display power trial at ~242 s.
   - `display power: step ...` lines, `trial 1 screen off/on: PASS`,
     `trial 2 suspend/resume with the screen off: PASS`, `trial done: 2 PASS 0 FAIL`;
   - no `REFUSED` step, no `suspend FALLBACK`;
   - `display_power_fallback` = `0 stuck_refusals 0 of 2 ...`.
2. **Battery** (int13-fix):
   - `MAX77705 PMIC id 05 rev 03 (owner)`; `/sys/class/power_supply` = ac battery usb wireless; no
     WATCHDOG KILLING; `sys.boot_completed=1`;
   - `charger wdt kick enabled: ... USB NTC >= 80.0 C ... safety timer ... charger restart
     (G-CHG-RESTART) OPEN` (r4; the r0-r3 packs: `closed`);
   - **G-CHG-RESTART open (r4):** in normal charging there is no restart write: no
     `G-CHG-RESTART:` line, the selftest shows `restarts=0/0 (G-CHG-RESTART open)` and
     `writes=` equals `kicks=`. A `G-CHG-RESTART: charger restarted after CHG_DTLS b ...` line
     (and `writes` = kicks + 2 per restart) appears only after a real stop: 4.9's full and the
     recharge at VCELL <= 4280 mV, a temperature/swelling/USB-connector stop longer than ~80 s
     at its recovery, the safety timer or CISD stop after the replug, or a watchdog that
     expired before the first kick. Never a `G-CHG-RESTART: ... failed` line; after every
     restart CNFG_00 is its probe value (`chg_cnfg_changed=0`) and charging goes on;
   - kicking while charging, wakeup source `max77705-chg-wdt` active only while charging;
   - `battery/lcd` follows the screen (`1`/`0`).
3. **NFC** (hw-5/hw-7):
   - `hw5 selftest: nfc PASS NCI version 0x10, CORE_RESET_RSP 40 00 03 00 10 00, CORE_INIT_RSP ...`
     with the last bytes starting **`45 00 51`**;
   - `/dev/sec-nfc` (nfc nfc 0660).
4. **Audio** (a6):
   - no `Illegal inmode` and no `ASoC: failed to register soundcard`;
   - `ls /dev/snd`: pcmC0D0p..C0D7p, pcmC0D8c..C0D14c, pcmC0D15p, comprC0D5, comprC0D24, controlC0;
   - `audio selftest A5: PASS ... capture_paths=5/5 accdet=running` at ~90 s;
   - `audio selftest PM: PASS` (int10);
   - `card "Star-Madera" registered at ~21000 ms` and the HPOUT2 cap lines;
   - then audio-a6.md section 8 items 2-5.
5. **Touch LP** (hw-6): hardware-6.md section 1.7.
   - `hw6 selftest: touch LP PASS`;
   - DT2W on, screen off: `low power on (screen off): flags 0x04`, a double tap wakes;
   - 30 screen off/on cycles, then `suspends refused 0, fallbacks 0` and `lp_fallback` = `0 0 0 0`;
   - nothing from the refusal paths of 2.1.
6. **s2idle** (eff-2): T1 (`sleep 15; echo mem`, s2idle <= 15 s), then:
   - `/sys/devices/system/cpu/cpu*/cpuidle/state*/s2idle/usage`: +1 per s2idle, WFI-S2I (state 2)
     on cpu0-3, C2 (state 1) on cpu4-7 after 45 s;
   - no C2-LOST, `PM: suspend exit`;
   - `/sys/power/suspend_stats` counts it;
   - s2idle no longer counts toward PID1's 600 s.
7. **Deep T2** (int12 section 8, fresh boot):
   - by 520 s: `echo deep`, `sleep 25; echo mem`, cable pulled, 3 min, power;
   - `deep request: deep allowed` and the sleep-1 deep cycle lines, no refusal, checks within 30 s;
   - the screen comes back on (sleep-3 screen on after the deep sleep).
8. **USB/adb** (build-38; scope in section 6: PID1's ACM/NCM gadget and adb over TCP, no Android
   MTP):
   - no `UDC core: g1: couldn't find an available UDC` lines and no `android_usb` EACCES lines;
   - PID1's `USB stage=gadget-bound ... udc=10c00000.dwc3` as before;
   - adb over NCM stays up past 170 s.
9. **NFC with G-NFC-BL** (`int14-nfcbl` pack, owner-approved after the 4.9 and 6.12 version checks
   passed, chip 45.00.51 = vendor). integration-13.md section 9 step 3:
   - the probe line `/dev/sec-nfc: ... gate G-NFC-FW closed, G-NFC-BL on (bootloader mode: command 1
     only), G-NFC-PWR ...`;
   - capture `adb logcat -b all -v time` and `dmesg -w | grep -iE "nfc|G-NFC"`, then Settings -> NFC
     on. Expected: no `refused` line, NFC stays on, an NDEF tag reads, and NFC off/on three times
     gives a new session each time;
   - `bootloader write of 8 bytes refused ... header 00 02 04 00`: the HAL wanted an update; stop and
     report (G-NFC-FW is the owner's decision). `session timed out` / `deadline passed`: report with
     the logcat;
   - then step 4: Bluetooth again, and a screen off/on with NFC on.
10. **S-RTC** (`int14-rtc`, only with the owner's go): int12 section 8 T3.

## 9. Open owner gates

- **Closed in every int14 DTB:** G-NFC-FW, S-RTC (except `-rtc`), G-SD, G-OTG, G-USBC-IRQ, G-HAPTIC,
  G-LED, G-NFC-PWR (not implemented: S2-PANEL-RAIL, S2-TOUCH-RAIL).
- **Open:** G-NFC-BL in `-nfcbl` and, from r6, in the daily DTB (owner-approved: chip firmware
  45.00.51 = vendor, the HAL sends only command 1; section 16); **G-CHG-RESTART in every int14
  DTB from r4** (daily, trial, `-rtc`, `-nfcbl`; owner decision 2026-11-15, "Open it
  (Recommended)", section 14).
- **Pending owner decisions after int14:**
  - S-RTC: "test it first" (owner, 2026-11-15): one attended T3 run with the `int14-rtc` pack,
    the daily decision after it; closed in daily and trial until then. (A wake-capable alarm
    would let the battery kick follow 4.9's 30 s wake instead of holding the wakeup source while
    charging, power-gates.md "When 4.9 kicks".)
  - the later charger gates of power-gates.md (G-CHG-CURRENT, G-CHG-MODE, G-CHG-CV).

## 10. Risks

- **Combined refusal bound** (2.1): r1 makes it 4 refused suspends in a row for every touch
  pattern (r0: 8 with a flapping IC). Modelled, not seen on hardware.
- **No suspend while charging:** the battery's wakeup source (int13-fix r3) keeps the phone out of
  suspend while it kicks. The owner kept it as the default until the S-RTC decision.
- **First time together on hardware:** sleep-3 display + hw-6 touch LP + eff-2 s2idle. Each passed
  alone (sleep-3 on eff2-r2), not all three in one boot. Checklist items 1, 5, 6 and 7 cover it.
- **Ramdisk build-38** is new. Its only change is the usb.rc overlay, proven by the manifest diff.
  If adb over USB regresses, build-37 is the fallback: same packs, ramdisk sha `8c6bdaee...`.
- **NFC:** hw-7's CORE_RESET fix passed alone (hw7 pack). With `-nfcbl`, the first HAL session in
  bootloader mode on 6.12 follows the owner's procedure, which stops at any refused update.
- **audio-a6:** card registration is fixed by the host model and config only; not yet run.

## 11. r1 ledger (Sol R1 APPROVED 1f712dca9, two nits)

| # | Finding | Change | Commit |
|---|---|---|---|
| S1 [nit] | `exynos9810-touch-lp-model.h:248`: touch acceptance refilled its refusal budget before the display aborted, so the combined bound was 4 for a steady IC but 8 for a flapping one | `e9810_tlp_suspend_decide()` no longer resets the count on an accepted attempt: touch has two refusals per screen-off interval, reset only by the screen on (`sec_ts_display_event()`, unchanged); the fallback is unchanged. `.resume` and `PM_POST_SUSPEND` cannot tell a sleep from an aborted suspend, so this is the simple rule. `sec_ts_y771.c` comments and the `LOW POWER GIVEN UP` line follow; hardware-6.md section 1.4b too | 6509f5404 |
| S1 tests | | `touch-lp-model-test`: at most 2 refusals per screen-off interval (6279514 checks, 0 failures). `int14-refusal-model`: at most **4** in a row for every touch pattern, flapping included, with deep and with s2idle requested (worst 4 and 4); mutation `r0-refill-on-accept` caught (8 again). Source mutant: the header with the refill restored fails both models (`int14-refusal-model.sh`) | 6509f5404 |
| S2 [nit] | `integration-14.md:197`: build-38's USB scope unclear | section 6 "USB scope": PID1's ACM/NCM gadget and adb over TCP kept; no Android MTP or other g1 function (g1 cannot bind while PID1 owns the UDC, as with build-37); charging control unaffected; ROM-RAM only. Checklist item 8 and risks updated | this doc commit |

**r1 build and tests** (tree 6509f5404):
- W=1 **0/0** on `sec_ts_y771.c`, the only includer of the touch model header;
- Image (incremental) rc 0, 0 warnings; a re-make compiles nothing; S2 guard rc 0; config
  `29ab86cf...` unchanged;
- the four DTBs rebuild **byte-identical** to r0 (no DT change);
- host suite (`tests-i14.sh`): all 29 entries rc 0, among them touch-lp-model-test,
  hw6-order-check (0 failures) and int14-refusal-model (with the source mutant).

**r1 artifacts** (Image `377ddc42a66630f6984ae1fd0a74478ef185af65c52399a73be1ab74f8b00cc4`, the r0 DTBs, ramdisk build-38 `0fcaaa6c...`, shim bbea959):

| Pack | recovery.img sha256 | manifest.json sha256 |
|---|---|---|
| `rom-ram/pack-romram-int14-r1` | `c27482b8bfe9dbface6d845fd29652127fcb7cda4fb0946e770d04a1f1650757` | `053091495f91ffa10eee598c1cf606a760c307d3f07783f33cb1b3aef799c4da` |
| `rom-ram/pack-romram-int14-rtc-r1` | `3b321dd22d986d37b9de6d201e1d0a8a089b2d5030441ce3158ee40e2a06459a` | `851742428e3d19751815cd1550494070bf65b9af7b3b64d38e1c10012cd0c3a2` |
| `rom-ram/pack-romram-int14-nfcbl-r1` | `3ec4cad1b24e5aac3abf9aa3ea5833a4895c97a3db8375f3d57a6ac634100b4b` | `2dd44f65b3953f9c59bac6aacd3fdc81aac53c6e13a61f6e42d758f9a011d504` |

PC: `trial-romram-20261104\int14-r1\`, `\int14-rtc-r1\`, `\int14-nfcbl-r1\` (`SHA256SUMS`,
`PROVENANCE.txt`). They supersede the r0 packs. First hardware run (r0 `int14` pack, owner): inconclusive. The kernel
ran clean to 600 s, but PID1 showed `ready=0 probe_req=0 start_req=0`: the PC's READY frame never
reached the phone (the PC was failing), so Lineage never started. The owner reruns it. The trial checklist (section 8) is unchanged.

## 12. r2: the kernel log ring and the ROM-RAM serial handshake

### Hardware

| Run | Result |
|---|---|
| int14 r0, twice | the kernel ran clean to 600 s, but the PC's `CROWNLTE-UFS-READY-1` got no answer: serial-ready.bin 0 bytes; PID1 heartbeat `ready=0 ... sent=0 cache_dropped=0 kmsg_lost=2` to the deadline; Lineage never started. COM7 (ACM, 1D6B:0104 MI_00) and NCM (MI_02) enumerated and opened |
| `int14-r1-b37` (A/B ramdisk) | built, superseded by the next row |
| `int14-r1-logbuf19` (int14 r1 + `LOG_BUF_SHIFT=19`, build-38) | **PASS**: READY, PROBE + START at 28.8 s, `kmsg_lost=0`; `sys.boot_completed=1`; battery 99 % charging, `battery/lcd` 1; NFC self-test PASS 45.00.51; 26 sensors, Wi-Fi and BT on; display trial `2 PASS 0 FAIL`, also the wake after Android's own blank at 91 s; hw-6 touch LP entered at the screen off, wake armed, 0x60c bit 8, 0 refusals. One failure: audio-a6's cap list names `HPOUT1L Input 1`, which does not exist, so the card fails closed (audio-a6 r2, int14 r3) |

### Root cause

- **PID1's gate.** ROM-RAM PID1 (`init.c`) keeps the whole kernel log for the host. It disables
  its UFS/ROM stage when it loses kernel-log records before the probe: `ufs_fail("kernel-log-loss")`
  on an `EPIPE` from `/dev/kmsg`. After that it ignores READY (only the DONE frame is matched) and
  forwards nothing, because forwarding starts only once READY was accepted (`init.c:1191`). So
  `ready=0 sent=0` with the gadget bound: both directions look dead, but the USB path was fine.
  - `EPIPE` means the printk ring overwrote records the reader had not read yet.
  - Both int14 r0 runs: `kmsg_lost=2`. Every passing run (eff2-r2, i13fix, hw7, sleep3-r4,
    sleep3-r6): `kmsg_lost=0`.
- **The edge.** The ring was 128 KiB (`LOG_BUF_SHIFT=17`).
  - Every build logs about 150 KB of kernel log in the first 3 s. PID1's cache held 146-150 KB at
    its start in every passing run, so the ring is already full when PID1 runs.
  - PID1 announces its startup lines (cmdline, meminfo, payload id) into the same ring and opens
    the `/dev/kmsg` reader at 2.19 s (`init.c:1117`).
  - Its loop then binds the USB gadget (`gadget()`, the UDC write) **before** its first drain. The
    oldest records are overwritten during that window while the kernel keeps logging.
  - Every build sat at the edge; int14's slightly different early log tipped it over. The
    largest bursts of the passing runs (15-26 KB per 100 ms) are not the issue, and PID1 drains
    every 50 ms once its loop runs.
- **Ruled out:** build-38 (PID1 binary `cc484884...`, init.c, romram.h and the templates are
  identical to build-37; the usb.rc overlay runs only after READY); a fixed ttyGS0 device number
  (PID1 opens `/dev/ttyGS0` by name on devtmpfs); USB, PHY, gadget, typec and tty code (no file
  changed int13 -> int14).

### Fix

- **`CONFIG_LOG_BUF_SHIFT=19`** (512 KiB), the 4.9 value (`/root/crownlte-hid-kernel/arch/arm64/
  configs/exynos9810-crownlte_defconfig`; `LOG_CPU_MAX_BUF_SHIFT` unset there, so the default 12
  as here).
  - That is about 384 KiB of headroom over the 3 s boot backlog: roughly 15 s of PID1 not
    draining at the measured early average (20-27 KB/s), or 1.5 s at the peak burst rate (26 KB
    per 100 ms).
  - `crownlte-int14.config` is byte-identical to the logbuf19 trial config (`de8e1bb6`).
- **One config for every DTB.** The daily DTB uses the same Image and config as the trials, so
  the daily kernel has the same value. No bootargs set `log_buf_len`.
- **Cost:** +1,728 KiB of kernel memory on arm64. +384 KiB is text storage; the rest is the
  printk descriptor ring and the per-record metadata, which grow with it (16384 instead of 4096
  records of 24 + 88 bytes, +1,344 KiB).

### ROM-RAM PID1 robustness (ramdisk build-39, ships with int14 r3)

1. **Drain before the gadget.** Drain `/dev/kmsg` until `EAGAIN` right after opening it, and
   before every blocking setup step (the gadget bind, the serial open). This reduces the exposure
   this run hit; a blocking step that takes long enough can still overflow the ring, so the
   512 KiB buffer stays.
2. **Show the reason.** Put the stage's disable reason into every heartbeat (`stage=disabled:
   kernel-log-loss`). The pmsg tail then shows it; this time only `kmsg_lost=2` pointed at it.
3. **Tell the host.** When the stage is disabled, answer READY with a fixed one-line frame (for
   example `CROWNLTE-UFS-DISABLED-1 <reason>`) instead of silence, so the PC capture names the
   cause.

The `kernel-log-loss` gate stays as it is: an `EPIPE`, even on the first read, means records that
were available when the reader opened were overwritten afterwards, so the complete-log guarantee
the UFS stage depends on no longer holds (Sol R3-S2).

### r2 ledger

| # | Change | Commit |
|---|---|---|
| serial handshake | `CONFIG_LOG_BUF_SHIFT=19` in `crownlte-int14.config` (4.9 value), as tested by `int14-r1-logbuf19` | 00a3c7a3a |
| doc | this section; section 4 | this doc commit |
| audio-a6 r2 | not in r2: merged as int14 r3 once Sol approves it | - |
| Sol R3 doc nits (r2 approved) | S1 memory cost +1,728 KiB (+384 KiB text); S2 the EPIPE proposal dropped, the gate stays; S3 the drain runs until `EAGAIN` and reduces exposure (the 512 KiB buffer stays); S4 section 4 config hash `de8e1bb6...` | this doc commit |

**r2 build and tests** (tree 00a3c7a3a):
- config stable under olddefconfig;
- W=1 0/0 on `kernel/printk/printk.c`, the C code the change affects (no source changed);
- Image rc 0, 41 warnings, all vendor bcmdhd (recompiled for the config); a re-make compiles nothing; S2 guard rc 0;
- the four DTBs rebuild **byte-identical** to r0/r1 (no DT change);
- host suite: all 29 entries rc 0.

**r2 artifacts** (Image `e86e80d1a8f15e253c88082bf471084be05a23ddf100b6c181c7670d9c6836c4`, config `de8e1bb6...`, the int14 DTBs, ramdisk build-38
`0fcaaa6c...`, shim bbea959):

| Pack | recovery.img sha256 | manifest.json sha256 |
|---|---|---|
| `rom-ram/pack-romram-int14-r2` | `f53cd49aacdda120ebfdd56d09cdad610434bb38e68f151a4059a7bf7cd76474` | `20a898b8c3dba45db19d7ace29138565823053656451391e22791f101d25abad` |
| `rom-ram/pack-romram-int14-rtc-r2` | `5e8e98f757f7dc8b7aef909b1a85d09733dd3a9c986bffd683576b1b1a1ae32b` | `23fa02e6adac4f9c2e2db42efc2f5e0e8a5b6abb5b4e5c86a30acc1e856b208e` |
| `rom-ram/pack-romram-int14-nfcbl-r2` | `05cdf92b54fc771d03ef45a8a8687b9e13b2651e5db6e175504c20b1cccd2538` | `50f3d0751b873b2b6c9f13fa6ff2b3aacc8e576654f9d23526ff7b0e97748fc1` |

PC: `trial-romram-20261104\int14-r2\`, `\int14-rtc-r2\`, `\int14-nfcbl-r2\` (`SHA256SUMS`,
`PROVENANCE.txt`). The trial checklist (section 8) stands; item 4 (audio) waits for r3.

## 13. r3: audio-a6 r3 and the ROM-RAM PID1 ramdisk

### Merge

`crownlte-audio-a6` `40eabf4af..1b5eed246` (Sol A6 R4 APPROVE) merged into int14 r2
(`467704c55`) as `5310b3628`, no conflicts. The merged `sound/` tree and the two a6 tools are
byte-identical to the a6 tip. No config or DT change.

- **r2** (`a8cfaad8f`): the output gate is wrapped after the DAPM widgets exist. On hardware the
  card already registers with r2: cap verified in cache and hardware, `capture_paths=5/5`,
  accdet running (owner's run).
- **r3** (`d44a1c728`): the shared mode controls are named `IN1 Mode` / `IN2 Mode`, as 6.12's
  `dapm_create_or_share_kcontrol()` names a shared template; `a6-names-check.py` models that
  sharing (`08000b645`).

### Ramdisk

The r3 packs carry ramdisk **build-40** (`romram-adb-audio-pid1` `f963c23`, build-38's options):
section 12's PID1 items 1-3 (the drain until `EAGAIN` before the gadget bind and the serial open;
`ufs_stage=ok|disabled:<reason> ufs_errno=<n>` in the heartbeat; READY answered with
`CROWNLTE-UFS-DISABLED-1 reason=<r> errno=<e>` plus the cached log while the stage is disabled),
the `remember()` drop accounting fix (`35619be`) and Sol R1's reopen newline (`f963c23`). The gates
are unchanged. Compared with build-38, only `/init` differs; `manifest.txt` (`ed614685...`) and the
file set are identical.

Sol R2 on `f963c23` found that the reopen newline could also land inside an intact record after
the cache compaction that follows the probe (log stream only; no gate or stage affected).
**build-41** (`04d7074`, `9c899d79...`) fixes it with an explicit gap flag; when Sol passes that
round, the three packs are rebuilt with build-41 under new names (this section's table gains them).

### r3 ledger

| # | Change | Commit |
|---|---|---|
| audio-a6 r3 | merge `40eabf4af..1b5eed246` | 5310b3628 |
| ramdisk | build-40 `db24f6259f3a714ddb4a3eac511d818bea451547821436e266d1dec163f09d8e` (PID1 `c416f1b5...`) instead of build-38 | packs |
| host suite | `tests-i14.sh` gains `a6-names-check.py` and its `--mutations` | int14-tools |
| doc | this section | this doc commit |
| r3b packs (PID1 Sol R3 APPROVED `04d7074`) | the r3 kernel, config and DTBs unchanged; ramdisk build-41 `9c899d792103106853ad0ca181560c7e8755d4a0e4ca6ce88ca63a4574b27ad5` (PID1 `593d4e1b...`: newline only at an explicit stream gap) instead of build-40; the r3 packs stay | the r3b ledger doc commit |

**r3 build and tests** (tree 5310b3628):
- config `crownlte-int14.config` `de8e1bb6...` unchanged, stable through the build;
- W=1 (forced: the objects removed first) on the four a6 C files `star-a5.c`, `abox-a5.c`,
  `madera.c`, `extcon-madera.c`: 0 warnings, 0 errors; the four objects were then rebuilt with the
  normal flags for the packed Image;
- Image rc 0, 0 warnings (incremental: `madera.c`, `star-a5.c` and the version objects); a
  re-make compiles nothing; S2 guard rc 0;
- the four DTBs rebuild **byte-identical** to r0/r1/r2 (no DT change);
- host suite: all 31 entries rc 0, among them `a6-names-check` PASS, `--mutations` 11 of 11,
  `a6-cap-model` PASS, audio-pm-model with its 6 mutations, kick49 and its 30 mutants.

**r3 artifacts** (Image `a648b720d6f7de21d466422c9d8f7a141d1fdc825600466e9eb6281a3ac163d8`, config
`de8e1bb6...`, the int14 DTBs, ramdisk build-40 `db24f625...`, shim bbea959):

| Pack | recovery.img sha256 | manifest.json sha256 |
|---|---|---|
| `rom-ram/pack-romram-int14-r3` | `572e5090e4f0f646b27ae08bdb160c8236f7140599a1dd9a0ec7c4ead7cc186b` | `67278cfc1cba9e862b14ce84ce4c3ebf34386a7bdeebf7056aa0f795e0988161` |
| `rom-ram/pack-romram-int14-rtc-r3` | `8ad313f8bd918f749451858457fc33267eb0e885103eff84ebbddce17b442db5` | `dfc537900c407c765e056b086e496f13374c58c3cb432fafd5f2a3f31d448daf` |
| `rom-ram/pack-romram-int14-nfcbl-r3` | `9083bf8a618cbe542ff1919b4e12cc55667c0b83ccbe9084c166ff32dab4bb56` | `6989d62dbf6dd69940cffac1bc534b613ac7e380b67e54fbe8b6928cc2da20f8` |

PC: `trial-romram-20261104\int14-r3\`, `\int14-rtc-r3\`, `\int14-nfcbl-r3\` (`SHA256SUMS`,
`PROVENANCE.txt`).

**r3b artifacts** (the same Image `a648b720...`, config `de8e1bb6...` and int14 DTBs; ramdisk
build-41 `9c899d79...`, PID1 Sol R3 APPROVED; shim bbea959; kernel source label 5310b3628):

| Pack | recovery.img sha256 | manifest.json sha256 |
|---|---|---|
| `rom-ram/pack-romram-int14-r3b` | `e5ac5fee5c22e80415f778d4f006eb8cd7a85fc01dafff21ea1098f4ed35ebfe` | `cb02daaa412c71dba072233bc921c250126390953533a0702b5c9890a3b099ac` |
| `rom-ram/pack-romram-int14-rtc-r3b` | `50e9398026db5ad50d95cd371dd3518b86c64f4dd14afc03002261cece343756` | `d5553e5c0d81a295de487f38fc0903b6bd99ae7ef12a4bb5ea977b0a6ab3ec69` |
| `rom-ram/pack-romram-int14-nfcbl-r3b` | `19592aebbd92f45576a24791b304245172db9d4f6ada3e658092f02da57d6620` | `010843130b7b783e7f4e28bb18afe6ea711692c8f472c95d1386581d47e9fdb0` |

PC: `trial-romram-20261104\int14-r3b\`, `\int14-rtc-r3b\`, `\int14-nfcbl-r3b\` (`SHA256SUMS`,
`PROVENANCE.txt`). The trial checklist (section 8) stands for r3 and r3b, item 4 (audio) included.
Serial: with
the stage disabled, the capture now gets the `CROWNLTE-UFS-DISABLED-1` line and the log instead
of silence (RUN-SHEET.md in the rom-ram source).

## 14. r4: G-CHG-RESTART open (owner decision 2026-11-15)

### Hardware (int14-r3, build-40, owner's run)

PASS on every automated check: `sys.boot_completed=1`; battery 99 % Charging, charger NTC
42.6 C with the kicks going on (`writes=12`); adc and battery selftests PASS; `StarMadera` in
`/proc/asound` (19 nodes), `audio selftest A5: PASS` (`unexpected_missing=0`,
`capture_paths=5/5`, `hw_cap 0/0`); NFC PASS, exact match; 26 sensors, Wi-Fi and BT on; display
trial `2 PASS 0 FAIL`; hw-6 touch LP armed (0x60c bit 8, 0 refusals); clean to 600 s.

### Owner decisions

- **G-CHG-RESTART: OPEN** ("Open it (Recommended)": behave like 4.9, charging restarts by itself
  once the temperature recovers, with read-back and retries so it never leaves charging off).
  `samsung,charger-wdt-restart` in the daily DTB and all trial DTBs (int14, `-rtc`, `-nfcbl`).
- **S-RTC: "test it first".** One attended T3 run with `int14-rtc` later today; the daily decision
  after it. Closed in daily and trial.

### The full-charge stop / recharge path, re-checked

Active only with the gate open, now the live behaviour (power-gates.md "Recovery after the
watchdog expired"):
- **Normal charging:** CHARGING with charging_mode 1ST, CHG_DTLS 0x0-0x3 (0x4 below 4.9's full
  conditions): kicks every 10 s, no restart write (a restart needs CHG_DTLS 0x08/0x0B at a kick
  or the recharge edge).
- **Full:** 4.9's 2nd full (CHG_DTLS 0x4, VCELL >= 4250 mV, capacity 100 %, on a 30 s poll):
  status FULL, charging_mode NONE, the kick stops ("full (4.9: charging off until VCELL <= 4280
  mV, then G-CHG-RESTART recharges)"), the charger watchdog ends charging (0x0B) like 4.9's CHG
  off; the wakeup source is released (4.9 polls hourly there).
- **Recharge:** VCELL <= 4280 mV (4200 mV in the cold tier), outside swelling: the recharge
  edge; the next allowed kick restarts the charger (CHG off, CHG on, read back), as 4.9 sets CHG
  again. An unplug before that kick drops the edge (4.9's detach clears is_recharging).
- **Recoveries:** a temperature, swelling or USB-connector stop over ~80 s: the first kick at the
  recovery finds 0x0B and restarts; the wakeup source is held while such a recoverable stop waits
  (Sol R4-S6), not after the full, the safety timer, CISD or a missing battery.
- **Failure:** the CHG-on of a restart fails: CNFG_00 stays CHG-cleared, the retry runs every
  poll (and at unbind and shutdown), no kick meanwhile (CNFG_00 is not its probe value).
  **Finding, fixed (3b8aed4d2):** that state was neither "kicking" nor a recoverable policy stop,
  so the wakeup source was released and the retry could wait for the next wake with charging off.
  It is now held while a CHG-on is pending (with an input, or when the sample failed).
- **Nit, fixed (r4):** the battery selftest labelled its write count "(CNFG_06 WDTCLR kicks only)"
  also with the gate open; now "(CNFG_06 WDTCLR kicks and G-CHG-RESTART CNFG_00 CHG off/on only)".

### Model (`kick49-test.py`, r4)

The harness also compiles the driver's `mx_chg_restart()`, `mx_chg_restart_on()`,
`mx_chg_restart_retry()` and `mx_kick_ws()` against stub CNFG_00/CHG_DTLS registers, in
`mx_kick_supervise()`'s order, and checks every poll: closed, no restart write ever; open (no
injected failure), a kick restarts exactly when CHG_DTLS is 0x08/0x0B or a 4.9 recharge is
pending since the last restart and the last unplug, 2 writes each, CNFG_00 at its probe value
after every poll, no write without a kick. Every named scenario runs with both gate values. New
gate-open scenarios: 6600 polls of normal charging (no write); the full stop and recharge (with
CHG_DTLS 0x0B, and still 0x4, at the recharge); the recharge dropped by an unplug; overheat,
cold, swelling and USB-connector stops of 2 min and their recovery (one restart each); a
charger that stays 0x0B (restarted at every kick, as 4.9); 0x08; the safety-timer stop and
replug; a failing CHG-on (1 and 3 times: retried every poll, no kick and the wakeup source held
while CHG is cleared). Random walks: 51027 restarts, each checked against its cause.
Mutants: 41 of 41 caught (11 new: the full stop and the recharge rule with the gate open, the
recharge edge ignored, not consumed or kept over an unplug, 0x08 and 0x0B ignored, the gate
ignored, no retry, a failed CHG-on not retried, the wakeup source not held).

### Trial checklist addition

Section 8 item 2 (battery), with the gate open: no restart write in normal charging; restart
lines only after a real stop (the list there).

### r4 ledger

| # | Change | Commit |
|---|---|---|
| finding | wakeup source held while a G-CHG-RESTART CHG-on is pending | 3b8aed4d2 |
| model | `kick49-test.py` runs the restart path, both gate values everywhere; `kick49-mutants.sh` +11 | b874405dd |
| G-CHG-RESTART open | `exynos9810-crownlte-g-chg-restart.dtsi` in the int14 daily and trial DTBs | bbc1984fe |
| nit | selftest write label with the gate open | 27a985b94 |
| doc | power-gates.md (the gate open, the restart conditions, expected log); this section; sections 3, 8, 9 | this doc commit |

**r4 build and tests** (tree 27a985b94):
- config `de8e1bb6...` unchanged, stable through the build;
- W=1 (forced) on `max77705-ro-battery.c`: 0 warnings, 0 errors; then rebuilt with the normal flags;
- Image rc 0, 0 warnings; a re-make compiles nothing; S2 guard rc 0;
- DTBs: daily `70ce536a`, trial `17650d5a`, `-rtc` `13ac603f`, `-nfcbl` `fadfe76c`
  (34 dtc warnings each, as r3);
- **flattened composition check** (`int14-tools/i14check-r4.py`): i14check.py's r0-r3 composition
  0 mismatches; r4 = r3 + exactly `samsung,charger-wdt-restart` on `battery-monitor@36` in all
  four (0 mismatches); gates open: daily and trial {G-CHG-RESTART}, `-rtc` {G-CHG-RESTART, S-RTC},
  `-nfcbl` {G-CHG-RESTART, G-NFC-BL}; the restart property next to the kick, node okay;
- **dt-bus-check** on the four: 0 findings;
- host suite: all 31 entries rc 0 (kick49 PASS, kick49 mutants 41 of 41).

**r4 artifacts** (Image `391dcc1e0d5ce6520a10089ac3fab83eac0400cdcec13599a454965b0a299631`, config `de8e1bb6...`, the r4 DTBs, ramdisk build-41
`9c899d79...`, shim bbea959):

| Pack | recovery.img sha256 | manifest.json sha256 |
|---|---|---|
| `rom-ram/pack-romram-int14-r4` | `7e32495d25997469e053e76fd854a694766d69a8265a68facedf1d6eefaf7d70` | `1db8f42ac3d49a2de20ec32fe195e98085080efeac9dc5b5d5bbf7c9ee1da895` |
| `rom-ram/pack-romram-int14-rtc-r4` | `67d51d164b418d703d10aefc6d1885fdcd3b6e28f57054d5e10fd49e07a24f66` | `990fe3b9781a6cff8fcf575d9a3dc3120a4af7e2e1580c92de87740d45c00e10` |
| `rom-ram/pack-romram-int14-nfcbl-r4` | `5c908b8d59ce79083083ccbd79a6484e6bcee58109c5ece5e344667105cbcc91` | `fb1b63e1c8f3781d1d1db4d0c2f7e88b9e4245b2edbc9fe939b8ca4df3a9f2d7` |

PC: `trial-romram-20261104\int14-r4\`, `\int14-rtc-r4\`, `\int14-nfcbl-r4\` (`SHA256SUMS`,
`PROVENANCE.txt`). The trial checklist (section 8, item 2 with the G-CHG-RESTART addition)
applies; S-RTC (`int14-rtc-r4`) only in the owner's attended T3 run.

## 15. r5: the owed CHG-on (Sol R4 CHANGES on b00f57d98)

### Findings and fixes

| # | Finding (Sol R4, reproduced with the extracted driver code) | Change | Commit |
|---|---|---|---|
| S1 [blocker] | `max77705-ro-battery.c:2001`: a pending CHG-on retry ran at the start of every poll, before the kick check, so it set CHG during a 4.9 stop (missing battery: CNFG_00 0x14 -> 0x15 with the log saying "battery missing"; overheat the same); refusing the next kick left charging on until the watchdog expired | the owed CHG-on runs only in `mx_chg_restart_gate()`, right after `mx_kick_check()` passed on a fresh valid sample (4.9 would charge: temperature, swelling, USB connector, CISD, safety timer, battery present, input, limits); during a stop it stays owed and CHG stays cleared; `mx_cnfg00_ok()`: the check accepts CNFG_00 with CHG cleared only while the CHG-on is owed. Unbind/shutdown (`mx_chg_restart_unbind()`): only when the last poll's check passed or the input is confirmed unplugged (inert), never with a permanent kick fault; during a stop CHG stays cleared, as 4.9 leaves it | e0fa2a1ed |
| S2 [should] | `:1981`: the r4 hold for a pending CHG-on came back on battery: a failed sample after a confirmed unplug took it again (`!s`), so persistent failures could block suspend; kick_dead was ignored | the last confirmed input (`in_state`) is kept across failed samples; a confirmed unplug ends the pending restart (the owed CHG-on moves to the next attach, `chg_reinit`: 4.9 re-initialises charging there) and releases the hold; the hold needs the input confirmed plugged, no permanent kick fault, and a stop that can end with the input kept (not the safety timer or CISD, not an input over/undervoltage, not 4.9's full) | e0fa2a1ed |
| model | the S1 invariant and the S2 cases | `kick49-test.py`: `mx_kick_supervise()`'s r5 order with the driver's `mx_cnfg00_ok()`, `mx_chg_on_owed()`, `mx_chg_restart_gate()`, `mx_chg_restart_unbind()`; per-poll injections (failing CHG-on writes, failed samples, a permanent kick fault, an unbind); **on every poll of every sequence: no CHG-on write where 4.9 has charging off** | 975cc02c6 |

### Model (`kick49-test.py`, r5)

- A CHG-on owed by a failed restart crossing into a stop: missing battery, overheat, cold, high
  swelling, USB connector, input overvoltage, input undervoltage, 4.9's full (then the recharge),
  CISD (until unplug), safety timer (until unplug). Each: CHG cleared through the stop, set again
  only at the first poll 4.9 charges again (after the replug for CISD and the safety timer); the
  wakeup source held through the stops that can end with the input kept (missing battery,
  temperature, swelling, USB connector), released in the others.
- Sol R4-S2: CHG-on owed, confirmed unplug, then 5 failed samples: no hold, no write; the attach
  sets CHG again. Failed samples while the last confirmed input is plugged: held, no write; the
  next valid sample sets CHG again. A permanent kick fault while owed: released, never written.
- Unbind with a CHG-on owed: set when the last poll's check passed; left cleared during an
  overheat stop and with a permanent kick fault; set when unplugged (inert).
- Random walks: failing CHG-on writes in 466 of the gate-open walks (837 failed CHG-on attempts),
  every poll checked against the invariant; 50977 restarts, each checked against its cause; 0
  mismatches against the 4.9 model.
- Mutants: 52 of 52 caught (11 new: the CHG-on before the policy (S1), the check refusing the owed
  CHG-on, the S2 hold after an unplug (both halves together; each alone is equivalent), the input
  not remembered, the hold ignoring kick_dead, in the safety/CISD stop, with an input fault, at the
  full, the unbind ignoring the policy, kick_dead or the unplugged case).

### r5 ledger

| # | Change | Commit |
|---|---|---|
| S1, S2 | the owed CHG-on only where 4.9 charges; the hold and the unplug | e0fa2a1ed |
| model | kick49 r5 (invariant, 21 new scenarios, random failures, 52 mutants) | 975cc02c6 |
| doc | power-gates.md (the owed CHG-on, the hold); this section | this doc commit |

**r5 build and tests** (tree 975cc02c6):
- config `de8e1bb6...` unchanged, stable through the build;
- W=1 (forced) on `max77705-ro-battery.c`: 0 warnings, 0 errors; then rebuilt with the normal flags;
- Image rc 0, 0 warnings; a re-make compiles nothing; S2 guard rc 0;
- the four DTBs rebuild **byte-identical to r4** (daily `70ce536a`, trial `17650d5a`, `-rtc`
  `13ac603f`, `-nfcbl` `fadfe76c`); dt-bus-check 0 findings; `i14check-r4.py` PASS;
- host suite: all 31 entries rc 0 (kick49 PASS, kick49 mutants 52 of 52).

**r5 artifacts** (Image `c58d97bed2a045dd290979d95b4ffdda6f2442deb6ffcaa9f04258d9e94db60a`, config `de8e1bb6...`, the r4 DTBs, ramdisk build-41
`9c899d79...`, shim bbea959):

| Pack | recovery.img sha256 | manifest.json sha256 |
|---|---|---|
| `rom-ram/pack-romram-int14-r5` | `36922f781a499ee326b58adefd8e022d031903c88d9db485e3e5b15d71a88bd0` | `20efac7fc65042b3b7ed4128d523f4aaad78bea3d6a28b02a155ad58a18bb21f` |
| `rom-ram/pack-romram-int14-rtc-r5` | `257975424315f9d892c24a20254452779471df03507ed5f7f13f53a3fc93f895` | `d3387196e061dd5c09037d94d6add699aa34324729b589dca615226f7b42d3d0` |
| `rom-ram/pack-romram-int14-nfcbl-r5` | `df0ed4e6041a96d3751816a172d8c255c97acf320aa65efc33d532f12a954c4a` | `dc4132cf4ab2dd5d92493deb6e21dc47fc6815638b39b1c1affa0737d8396706` |

PC: `trial-romram-20261104\int14-r5\`, `\int14-rtc-r5\`, `\int14-nfcbl-r5\` (`SHA256SUMS`,
`PROVENANCE.txt`). They supersede the r4 packs. The trial checklist (section 8, item 2 with the
G-CHG-RESTART addition) applies; S-RTC (`int14-rtc-r5`) only in the owner's attended T3 run.

## 16. Sleep trial vehicles, the watchdog in deep sleep, r6 (NFC)

### Deep-default trial DTBs and packs (2026-11-16, attended session)

The ROM-RAM adb shell has no root, so Android autosleep (the DT default mem_sleep) is the only way
into deep. `523e42c76`: `exynos9810-crownlte-romram-v23a-int14-deep.dts` and `-int14-rtc-deep.dts` =
the int14 trial and `-rtc` DTBs with only `samsung,mem-sleep-default = "deep"` (flattened check:
exactly that 1 property differs; dt-bus-check 0 findings). DTBs `825f41ed...` and `bf18842a...`.

| Pack (Image `c58d97be...`, ramdisk build-41) | recovery.img sha256 | manifest.json sha256 |
|---|---|---|
| `rom-ram/pack-romram-int14-deep-r5` | `9586f1610170021291970da3b392caaa6601a527c2a74dfbf7f0bfdd40ca0dcb` | `22222d38ff15d66a87672ba08ab219551522b7b429c26e1bbec5099a7ec1ac93` |
| `rom-ram/pack-romram-int14-rtc-deep-r5` | `f380c4bcf1de4eb3fe904d4d6232e1b1ae20d59b85b1a402e41a67b1e370313c` | `7b581889a7b0b648f83283370874274fc2c38d03c572996452f1703716830357` |

They never slept: the attended run (int14-r5 `36922f78`, 02:52) showed that ROM-RAM PID1 masks
`/sys/power/{state,wakeup_count,mem_sleep,disk,autosleep}` in the container (step 5c, by design), so
Android's suspend service got EACCES. Hence the SLEEP_OK ramdisks below.

### SLEEP_OK ramdisks and packs

- **build-42** (`romram-adb-audio-pid1-sleep` `02ab1f0`, Sol R1 APPROVE; run-sheet nit `645876a`):
  build-41 + `SLEEP_OK=1`: the container keeps `/sys/power/state`, `wakeup_count`, `mem_sleep`
  (`disk`, `autosleep` and every UFS/SCSI/typec mask stay); the deadline and the independent restart
  timer run on CLOCK_BOOTTIME, the timer child arms a CLOCK_BOOTTIME_ALARM (EPOLLWAKEUP) at the
  deadline; `sleep_ok=1` in the banner and every heartbeat. `b3503c0e...`.
- **build-43** (`702ba02`): build-42 with a 420 s deadline; build.sh makes a SLEEP_OK ramdisk exactly
  420 s and every other ramdisk exactly 600 s. `2ebe5d71afa76ce1e23e69deed5f1b6c2fbe5dcc001358a02fa7dd39aa7e04ef`
  (PID1 identical to build-42; only `deadline_seconds` and the payload-id differ).
- Run sheet: RUN-SHEET.md "SLEEP_OK" (the restart rule, PID1 while unplugged, the expected s2idle and
  deep lines, the one-boot rtc-deep procedure).

| Pack | Image | DTB | ramdisk | recovery.img sha256 | manifest.json sha256 |
|---|---|---|---|---|---|
| `int14-sleep-r5` | r5 `c58d97be` | trial `17650d5a` | build-42 | `e091446a63bdd11e3d3c9bfe30688f64f8594d4bf9829f5cdcb5aa1b9820da5d` | `0035f9501936bc8ad692080599e3f5436fc169fa6f9d0701f8c0d419d117d8a5` |
| `int14-sleep-deep-r5` | r5 | deep `825f41ed` | build-42 | `8b1ab6f9eb95614027c9c8a546e95c88f5b05825792d92c2178192d28866275a` | `833d03f6b5fa3f2f7991df322315a5c2228dc3e4442c8dc7eac059f11ee81edb` |
| `int14-sleep-rtc-deep-r5` | r5 | rtc-deep `bf18842a` | build-42 | `fc65db83a218794e3eb7e34b7875729451b5fc9dd122f59c5f3033a841ffc42c` | `e0b904d4518b9a3e99885a9e5dbf6c1e18e69f2157b2fd4b71663ab8f709f8d3` |
| `int14-sleep-r6` | r6 `97d1e888` | trial `17650d5a` | build-43 | `d72ff56b6c50ef7d149d91eb4689b4db62aa67d5a91f0afe51cf5703e2a07df0` | `ab3d884721a7b074f0893eadfd344edefcdef8453a43672de2cb865c4c3fe52d` |
| `int14-sleep-rtc-deep-r6` | r6 | rtc-deep `bf18842a` | build-43 | `7d2859ff83f33491eab6517d45cf2d20d250e512486505384c8c968c21577ee4` | `2580c65ad810881185dbba10f91fe27813b2b35a4dcba8d18e0c775f11ab1f42` |

The r6 packs supersede the r5 sleep packs; there is no `-sleep-deep-r6` (the deep and RTC tests run
in one boot of `-sleep-rtc-deep-r6`). PC: `trial-romram-20261104\int14-sleep-r6\`,
`\int14-sleep-rtc-deep-r6\` (`SHA256SUMS`, `PROVENANCE.txt`).

### The CL0 watchdog in a deep sleep longer than 60 s: not a blocker (no change)

`s3c2410-wdt: deep system sleep keeps it armed (timeout 60 s)` (`samsung,keep-armed-in-deep-suspend`,
sleep-1 G7). Nothing pets it in deep sleep, and none is needed:
- **4.9 slept deep with it armed.** `watchdog_cl0@10050000` (index 0 = LITTLE_CLUSTER, `timeout-sec`
  30): its syscore suspend only pets and saves (`s3c2410_wdt.c:1036-1049`), the counter stays enabled
  with the reset on, into SYS_SLEEP; 4.9 phones sleep for hours, so the counter cannot reach its reset
  in SYS_SLEEP.
- **Same hardware sequence.** 6.12's `cal-if/exynos9810/flexpmu_cal_system_exynos9810.h` is
  byte-identical to 4.9's; it never writes PMU 0x408/0x40c and saves/restores the CMU_PERIS watchdog
  Q-channels (`QCH_CON_WDT_CLUSTER0_QCH`); same block at 0x10050000.
- **6.12 is 4.9 with a longer count**: 60 s instead of 30 s, reset enabled, PMU mask untouched; resume
  restarts it if WTCON was lost, else goes back to the run-time 30 s.
- **4.9's resume step is there**: 4.9 clears AUTOMATIC_WDT_RESET_DISABLE / MASK_WDT_RESET bit 24 at
  every resume; `exynos9810-sleep.c` `e9s_wdt_routing_fix()` does it after every deep sleep and reads
  both back (`wdt-routing` fault otherwise).
- What the 60 s still catches: a sleep entry that hangs with the clocks running.
- **Not yet run on hardware** (T2 was never run): the rtc-deep procedure includes 3 min of deep sleep;
  a reset ~60 s after `CPU_SUSPEND` would be sleep-1 F5 and a daily blocker.

### r6: the NFC HAL read spin with G-NFC-BL closed; G-NFC-BL open in daily

**Finding** (int14-r5 `36922f78`, 2026-11-16 02:52, `int14-r5\att3-0252\serial-ready.bin`): with
G-NFC-BL closed the HAL's SET_MODE bootloader was refused (chip off), and its read thread (SecHAL
pid 320) spun on `device_read: Read error ret = -1, errno = 19, retry:2`: 532694 lines in ~7 min,
PID1's cache dropped 83303828 bytes (the kernel log from ~140 to ~550 s lost), CPU and battery burnt.

**Cause** (the vendor `nfc_nci_sec.so`, sha256 `14c19ad4...`, decompiled): `read_thread()` blocks in
`select()` on `/dev/sec-nfc` and its closer pipe, without a timeout, and calls `device_read()` (3
`read()` attempts 2 ms apart, one log line) whenever `select()` reports the device readable;
`select()` counts EPOLLERR as readable. Our `poll()` returned EPOLLERR while the chip was off (4.9
returned `-ENODEV` cast to a mask, readable too; 4.9 never got there, it always allowed bootloader
mode). `device_set_mode()` ignores the ioctl result; the first write fails once and stops.

**Fix** (`1b2cac211`): `poll()` reports nothing ready while the chip is off and registers on
`read_wait` in every mode, so the HAL waits in `select()` until it closes the device or the chip,
powered by a later SET_MODE, raises its interrupt (`crownlte-sec-nfc-poll.h`). `read()`, `write()`,
the gates and the G-NFC-BL session are unchanged. The `-nfcbl` behaviour is unchanged: the attended
`-nfcbl` run (03:05: 6 tag reads, 3/3 toggles, only BL command 1) had 0 read errors and mode changes
0->2 / 2->2 only, i.e. never a poll with the chip off. Test: `sec-nfc-poll-test` (a model of the HAL's
`select()`/`device_read()` loop: 0 reads in 420 s with the chip off; 4.9's mask 70000 log lines; that
mutant caught).

**G-NFC-BL open in the daily DTB** (`eceb3e614`): the owner's rule holds (chip firmware 45.00.51 =
vendor image, the HAL sends only command 1; the `-nfcbl` trial passed attended). The daily DTB
includes `exynos9810-crownlte-hw5-nfc-bl.dtsi`. G-NFC-FW and G-NFC-PWR stay closed; the trial DTBs
other than `-nfcbl` keep G-NFC-BL closed (where the poll fix keeps the HAL quiet).

### r6 ledger

| # | Change | Commit |
|---|---|---|
| deep DTBs | `-int14-deep`, `-int14-rtc-deep` trial DTS (mem_sleep default deep) | 523e42c76 |
| NFC | no HAL read spin while the chip is off (poll mask), `sec-nfc-poll-test` | 1b2cac211 |
| G-NFC-BL | open in the daily DTB | eceb3e614 |
| ramdisk | build-42 SLEEP_OK (`02ab1f0`, nit `645876a`), build-43 420 s (`702ba02`) | romram-adb-audio-pid1-sleep |
| watchdog | deep > 60 s: no change needed (above) | - |
| doc | this section; sections 3, 9 | this doc commit |

**r6 build and tests** (tree eceb3e614):
- config `de8e1bb6...` unchanged, stable through the build;
- W=1 (forced) on `crownlte-sec-nfc.c`: 0 warnings, 0 errors; then rebuilt with the normal flags;
- Image `97d1e8887ab6754ecf058479dfcae6f5a259fd884026af753326da97589d179d`, rc 0, 0 warnings; a re-make
  compiles nothing; S2 guard rc 0;
- DTBs: daily `50db2a14882c156593b3996ea839f8d3f181c01f389acdefb78cfec47ed948a2` = r4 + exactly
  `samsung,g-nfc-bl-armed` on `nfc@27`, comparing everything except `/model`
  (`int14-tools/i14check-r6.py` excludes it); `/model` changes only its gate list, from
  "G-CHG-RESTART open" to "G-CHG-RESTART and G-NFC-BL open"; trial, `-rtc`, `-nfcbl`,
  `-deep`, `-rtc-deep` byte-identical to r4/r5; gates: daily {G-CHG-RESTART, G-NFC-BL}, trial
  {G-CHG-RESTART}, `-rtc` and `-rtc-deep` {G-CHG-RESTART, S-RTC}, `-nfcbl` {G-CHG-RESTART, G-NFC-BL};
  34 dtc warnings each; dt-bus-check 0 findings;
- host suite: all 32 entries rc 0 (new `sec-nfc-poll-test`; kick49 PASS, mutants 52 of 52).

No regular r6 trial packs were built (the r5 trial packs differ only in the NFC poll fix and the daily
DTB, which is not in a pack); the r6 sleep packs above carry the r6 Image.
