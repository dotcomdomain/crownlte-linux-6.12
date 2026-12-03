# crownlte integration 7: int6 + Bluetooth + suspend S0 drivers + big-only C2

Branch `crownlte-integration-7`. Build only; this exact combination has not run on the
phone yet. It is meant as the new baseline: every part has passed on hardware, on its own
branch or in a trial pack.

| Branch | Tip merged | Hardware result of that tip |
|---|---|---|
| `crownlte-integration-6` | 4148bf525 (base of this branch) | perf/EAS/thermal, DPU SysMMU display, Wi-Fi HAL scan, TEE T3 (DT off): hardware-tested 2026-11-07 (pack int6 8e4c5c46) |
| `crownlte-c2-s2` | 52bd689a7 (= int6 + c2-runtime 1ac3e6666 + C2 S2 fix round 1) | big C2 4-7: PASS with the c2-runtime code (pack int6-c2-r2 51a7699d: residency 83.5-85 % screen off, 509 s soak). LITTLE C2 1-3 on MCT local timers (pack int6-c2s2r1 95c60ed7): **FAIL** (cpu1 and cpu3 lost in the firmware stage, then a kernel panic). Only the big-only arming is used here |
| `crownlte-suspend-s0` | 60774ac87 | S0a-S0d PASS (pack acpm-suspend-s0-r3-s2 416fb7f3) |
| `crownlte-bt` | 19237177b (code e57473e08) | Bluetooth ON in Android with the ROM-RAM build-32 ramdisk (pack bt-b1-hal-r2-efs2 f2a8ee3d) |

## 1. Merges and conflict resolutions

```
4148bf525 crownlte-integration-6 (start of the branch)
6601c346b Merge branch crownlte-c2-s2        no conflicts (int6 is its merge base)
f1d0220b7 Merge branch crownlte-suspend-s0   conflicts: s3c2410_wdt.c, crownlte-wdt.h, dts Makefile
27ab82de3 Merge branch crownlte-bt           conflicts: exynos-usi.c, drivers/misc/Makefile, dts Makefile
f1e9e52b4 wifi: bcmdhd: crownlte: wl_event_q event data as a flexible array member
4f4d35012 arm64: dts: crownlte: ROM-RAM integration 7 DTB (int6 + BT + big-only C2, token 0xc2c20005)
563c14555 arm64: configs: the exact integration-7 kernel config
```

Merge order: c2-s2 first, because it is the newest and largest change to the watchdog; then
suspend-s0, then bt (it forks from `crownlte-wifi` 15cebae03, before integration-6).

**Watchdog: one implementation.** `crownlte-c2-runtime` cherry-picked the four suspend-s0
watchdog commits. Their stable patch-ids match:

| suspend-s0 | c2 cherry-pick | patch-id |
|---|---|---|
| 4800e0e24 keep-armed suspend and suspend-driver hooks | 68234bc90 | 9f7ade2a4bd3 |
| 766bcf035 deadline in the ping path | 89a2a1bc1 | 88f46400ca26 |
| 7c0493496 no stretched or late reload | e6c1f71a1 | e0d1a44646b8 |
| 7b58093af timeout changes serialized with the deadline | f8f6c8146 | 6abdbc5d0fe0 |

On top of these, c2 adds the single latched final stop `s3c2410wdt_crownlte_stop_petting(why)`
(ea54a6b81, replacing the C2-only stop d9c0de8a9/d72797164), the one-shot restart reload
(fbcc1d167) and the latch-aware guarded restart (47d657b15). suspend-s0 changes nothing
else in the watchdog. Resolution: `drivers/watchdog/s3c2410_wdt.c` and
`include/soc/samsung/crownlte-wdt.h` are taken unchanged from c2-s2 (`git diff
crownlte-c2-s2 -- <both>` is empty). The header differs from the suspend-s0 one only in its
leading comment. The API that `exynos9810-pm.c` calls (`s3c2410wdt_crownlte_ping`,
`_set_deadline`, `_state`, `_stop_petting`) is unchanged, so the suspend driver and the C2
detector share one latched final stop.

**`drivers/soc/samsung/exynos-usi.c`.** Integration-6 added the
`samsung,exynos9810-i2c-wrapper` variant (`fixed_i2c` in the variant data: odd CMGP HSI2C
channels, no SW_CONF). crownlte-bt added the per-node `samsung,no-sw-conf` property on
regular `samsung,exynos9810-usi` nodes (UART_BT 0x108400c0, USI10_I2C 0x109300c0). Both
skip the SYSREG SW_CONF selector. Resolution: the readback block in `exynos_usi_enable()`
runs for the 9810 USI data or the I2C wrapper. It skips the SW_CONF read and compare when
either flag is set (`no_sw_conf = fixed_i2c || usi->no_sw_conf`). The log lines are unchanged
on both sides: fixed_i2c still prints `sw_conf=00000000`, and no-sw-conf prints
`sw_conf=none`. The auto-merged rest composes: `fixed_i2c` returns from `parse_dt` before
`samsung,no-sw-conf` is read, `configure()` skips `set_sw_conf()` for fixed_i2c, and
`set_sw_conf()` only records the mode for no-sw-conf.

**Makefiles.** Both sides kept: the C2 drill, suspend S0 and BT diagnostic DTB lines in
`arch/arm64/boot/dts/exynos/Makefile`; `crownlte-s2dos05-diag.o` and
`samsung-bcm43xx-bt.o` in `drivers/misc/Makefile`.

Auto-merged files with changes from both sides were checked by reading them:
`exynos9810.dtsi` (only the disabled `system-suspend@14070000` node from suspend-s0),
`cal-if.c`/`cal-if.h` (`cal_pm_enter_unarmed`), `drivers/misc/Kconfig`.

## 2. Fixes in this integration

1. **Wi-Fi self-test disarmed** (int6 Sol review M1). `samsung,wifi-selftest` /
   `-ms = <150000>` are gone from `exynos9810-crownlte-romram-wifi.dtsi`. This came with
   c2-s2 (c2-runtime a6bcb13f5), and the int7 DTB confirms it (section 4). Nothing brings
   wlan0 up from the kernel any more; the HAL owns Wi-Fi.
2. **PMIC self-test write, corrected** (int6 Sol review m2). integration-6.md says the
   `s2mps18-pmic samsung,pmic-selftest` row writes "none". That is wrong. The DT also has
   `samsung,rtc-read-latch`, so before each RTC read the driver writes RTC UPDATE (0x02) =
   probe-time UPDATE value | RUDR (the read-latch strobe, as 4.9 `s2m_rtc_read_time()`).
   It never sets WUDR, AUDR or FREEZE and writes no time or alarm register
   (`drivers/mfd/s2mps18-acpm.c`, `s2mps18_acpm_rtc_read_time_regs()` and the UPDATE filter
   in the write path). The RTC class driver (`rtc-s2mps18-acpm.c`) writes the same strobe on
   each read. Section 5 has the corrected row.
3. **bcmdhd FORTIFY warning** on hardware: `memcpy: detected field-spanning write (size 508)
   of single field "e->edata" at .../wl_cfg80211.c:15545 (size 1)` (WARNING from
   `wl_cfg80211_event` via `dhd_rx_frame`). `struct wl_event_q` declared `s8 edata[1]`, but
   `wl_enq_event()` allocates `sizeof(struct wl_event_q) + datalen` and copies the payload
   into `edata`. Now `s8 edata[]` (flexible array member). The allocation (`wl_enq_event`)
   and both frees (`wl_put_event`, `wl_flush_eq`) use the same expression, so they stay
   paired. The buffer still covers `offsetof(edata) + datalen`. The only reader
   (`wl_event_handler`) passes `e->edata` on as a pointer, and no other code uses the
   struct. Check: the FORTIFY report string `"e->edata"` is in `wl_cfg80211.o` built with
   the old header (1 hit) and absent with the new one (0). W=1 warnings for that object are
   the same 15 vendor warnings before and after.

## 3. Config

`arch/arm64/configs/crownlte-int7.config` (sha256 708df60c) is the full `.config`. It is
built from the int6 config (`panel-bright-work/ko-int6-6aa6/config`, c7b917d1) +
`crownlte_c2.fragment` + `crownlte_bt.fragment` + `CONFIG_EXYNOS9810_PM=y` +
`CONFIG_PM_DEBUG=y`, then `olddefconfig`. `scripts/diffconfig` against int6:

| Option(s) | int6 | int7 | Why |
|---|---|---|---|
| `LOCKUP_DETECTOR`, `SOFTLOCKUP_DETECTOR`, `HARDLOCKUP_DETECTOR`, `HARDLOCKUP_DETECTOR_BUDDY`, `HARDLOCKUP_DETECTOR_COUNTS_HRTIMER`, `BOOTPARAM_HARDLOCKUP_PANIC` | n | y | `crownlte_c2.fragment`: buddy hard-lockup detector + panic, the generic backstop for a core lost in C2. Exactly the C2 hardware packs' config (668b03c4 = int6 + this fragment, int6-c2-r2 and int6-c2s2r1) |
| `BOOTPARAM_SOFTLOCKUP_PANIC`, `HARDLOCKUP_DETECTOR_PERF`, `HARDLOCKUP_DETECTOR_ARCH`, `SOFTLOCKUP_DETECTOR_INTR_STORM` | - | n | derived from the above (soft lockups are reported only) |
| `RFKILL` | n | y | BT: rfkill0 for the vendor HAL (`crownlte_bt.fragment`, ko-bt-b1-r2 config e94d322e) |
| `RFKILL_INPUT`, `RFKILL_GPIO` | - | n | BT fragment: RFKILL_INPUT would switch every BT rfkill at registration |
| `SAMSUNG_BCM43XX_BT` | - | y | BT power/rfkill driver |
| `EXYNOS9810_PM` | - | y | suspend S0 driver (as the S0 hardware Image, config 1ec1bef6); inert while its DT node is disabled (section 5) |
| `PM_DEBUG` | n | y | as the S0 hardware Image. Only S0c (pm_test levels) needs it. Adds `/sys/power/pm_test` and PM debug messages, but no boot-time behaviour |
| `PM_SLEEP_DEBUG` | - | y | derived from PM_DEBUG |
| `PM_ADVANCED_DEBUG`, `PM_TEST_SUSPEND`, `DPM_WATCHDOG` | - | n | defaults under PM_DEBUG |

Unchanged on purpose: `CONFIG_BT`, `SERIAL_DEV_BUS` and `GPIO_PCA953X` stay off (the BT
fragment requires that; int6 already has them off). HZ stays 250.
`MQ_IOSCHED_DEADLINE`, `THERMAL_GOV_POWER_ALLOCATOR`, `INPUT_CROWNLTE_BOOSTER` and
`CROWNLTE_S2DOS05_DIAG` stay as in int6: the BT and S0 configs differ there only because
those branches fork before perf. The S0 config's lack of PCI, Wi-Fi and IOMMU has the same
cause: it forks from integration-4.

## 4. DT: `exynos9810-crownlte-romram-v23a-int7.dts`

```
#include "exynos9810-crownlte-romram-v23a-int6.dts"   (Wi-Fi dtsi without the self-test)
#include "exynos9810-crownlte-c2.dtsi"                (quarantine page 0xff607000)
#include "exynos9810-crownlte-romram-bt.dtsi"         (new: BT B1 nodes as path overlays)
model = "... integration 7 (int6 + BT + big C2)"
cpuidle: samsung,c2-boot-cpus = <0xf0>; samsung,c2-arm-delay-ms = <45000>;
         samsung,c2-quarantine-trial-token = <0xc2c20005>;
```

Build: `KSRC=<tree> KO=<build dir> rom-ram/src/build-dtb.sh <dts> <dtb>`. DTB sha256 55c7e4ef.

`exynos9810-crownlte-romram-bt.dtsi` holds the Bluetooth block of `romram-bt-b1-gen.py`.
From `&{/soc@0/pinctrl@14050000}` to the end it is text-identical to
`panel-bright-work/dtb/exynos9810-crownlte-romram-bt-b1.dts`, the source of the BT HAL trial
DTB adedcd7d. The `serial1` alias is now an `&{/aliases}` overlay; the generator inserted
it into the flat aliases instead.

**Diff against the int6 DTB (297eb4f4).** The int6 source on `crownlte-integration-6`
rebuilds 297eb4f4 byte for byte. Both trees were compiled dts->dts, so phandle references
print as paths and labels (no renumbering noise). Every difference:

1. `/model`: integration 6 -> integration 7 string.
2. `/aliases`: + `serial1 = "/soc@0/usi@108400c0/serial@10840000"`.
3. + `/bluetooth` (`samsung,bcm43xx`, reg-on expander `gpio@22`, UART `serial@10840000`,
   bt-wake gpg2-0, host-wake gpa2-3, pinctrl bt-hostwake + bt-btwake, `samsung,bt-selftest`,
   `-ms = <40000>`, `samsung,bt-selftest-no-power`, okay).
4. + `/reserved-memory/c2-quarantine@ff607000` (4 KB, no-map).
5. `/reserved-memory/snapshot-after-pstore@fed18000` size 0x8f0000 -> 0x8ef000 (gives the
   last page to the quarantine record; 4.9 places nothing there).
6. `/soc@0/cpuidle@14070000`: + `memory-region = <&c2_quarantine>`,
   `samsung,c2-arm-delay-ms = <45000>`, `samsung,c2-boot-cpus = <0xf0>`,
   `samsung,c2-quarantine-trial-token = <0xc2c20005>`.
7. + pin groups: `pinctrl@10430000/bt-btwake-pins` (gpg2-0), `pinctrl@10830000/hsi2c25-bus-pins`
   (gpp6-2/3), `pinctrl@14050000/bt-hostwake-pins` (gpa2-3), `pinctrl@14050000/uart-bt-bus-pins`
   (gpq0-0..3).
8. + `/soc@0/usi@108400c0` (UART_BT wrapper, mode UART, no-sw-conf, clkreq-on) with
   `serial@10840000` (`samsung,exynos9810-uart`, SPI 422, FIFO 256).
9. + `/soc@0/usi@109300c0` (USI10_I2C wrapper, mode I2C, no-sw-conf) with
   `i2c@10930000` (SPI 437, 400 kHz) and `gpio@22` (`nxp,pcal6524`; no driver binds it).
10. `/wlan`: - `samsung,wifi-selftest`, - `samsung,wifi-selftest-ms`.

In the raw decompile (dtb->dts) only phandle values move in addition (the new nodes take
phandles 0x1d and up); every moved reference was checked to point at the same node.

**Against the hardware-proven big-only C2 DTB** (int6-c2-r2, 283b1243, built on c2-runtime
where the Wi-Fi self-test was already gone): the C2 part is identical apart from the token
0xc2c20001 -> 0xc2c20005. The MCT node `timer@10040000` is the int6 one (reg 0x800, G0
interrupt only, **no** `samsung,mct-local-timers`). The cpuidle node has **no**
`samsung,c2-little-enable`, `samsung,c2-little-limit`, `samsung,c2-little-local-timer` or
`samsung,c2-loss-drill-ms`.

## 5. What is armed at boot

| Time | DT property | What it does | Writes |
|---|---|---|---|
| boot | `pmic-diagnostic@60` (s2dos05, read-only) | S2DOS05 snapshots | none (IRQ reg 0x11 is clear-on-read, read once) |
| 40 s after cpufreq | `samsung,boot-qos-ms` (perf) | boot QoS release | none (freq QoS only) |
| 40 s | `bluetooth samsung,bt-selftest` + `-no-power` | **new vs int6.** Expander register dump over I2C, UART clocks + USI/UART register reads, rfkill index; skipped if userspace already unblocked BT | none: no expander write, no BT_REG_ON change. Takes the driver lock briefly (a HAL rfkill write at that moment waits) |
| 45 s | `cpuidle samsung,c2-boot-cpus = <0xf0>` | **new vs int6.** Persists the session ARMED, then arms C2 on cpu4-7 (needs the record cleared, section 6) | the quarantine page 0xff607000 (RAM only) |
| every 2 s | C2-LOST detector (with the record) | lost-core check | on a loss: record, watchdog final stop, reboot |
| 60 s | `samsung,perf-report-ms` (perf) | capacities/EM/EAS report | none |
| 95 s | `samsung,booster-selftest-ms` (perf) | synthetic touch through the booster | none (freq QoS minimums only) |
| 104 s | `adc samsung,adc-selftest-ms` | 5 conversions per channel | ADC conversion registers (normal read path) |
| 104.5 / 107 s | `battery-monitor@36` adc / `samsung,selftest-ms` | thermistors, FG/charger snapshot | only the existing `samsung,charger-wdt-kick` (CNFG_06 WDTCLR) |
| 105 s | `acpm-tmu samsung,tmu-selftest` | TMU readback over ACPM | none |
| 106 s | `s2mps18-pmic samsung,pmic-selftest` + `samsung,rtc-read-latch` | PMIC id, RTC reads | **RTC UPDATE (0x02) = base \| RUDR read-latch strobe before each RTC read** (corrects integration-6.md, which says "none"); no time, alarm, WUDR/AUDR or FREEZE write |
| 109 s | `touchscreen@48 samsung,touch-selftest` | chip id / fw version read | none |

**Off**:
- the Wi-Fi 150 s self-test (removed);
- `display-handover samsung,display-selftest` (node disabled, as in int6);
- every TEE stage (node disabled);
- every C2 drill, LITTLE C2 and the MCT local timers (section 4).
- **Suspend S0: `system-suspend@14070000` is `status = "disabled"` in exynos9810.dtsi, so dtc
  leaves it out of the flat int7 DTB entirely (it is absent, not present-and-disabled).
  Without an available node, `e9810_pm_init()` queues no report work and the driver never
  probes. Nothing in S0 runs: no watchdog deadline, no PMU snapshot, no hotplug/STARTING
  hooks, no syscore or `suspend_set_ops`, no S0 thread. The S0 stages would not suit a daily
  baseline even though S0a only reads. The driver cannot run S0a alone (it refuses DTs
  without stages; S0a always runs first, before the others). Every run also installs a
  watchdog deadline, which resets the phone if the thread stalls. S0b-S0d hotplug cores and
  run pm_suspend levels. The other suspend-s0 code is passive until called:
  `pm_suspend_test_level()` (no caller), the ACPM APM-log snapshot, `cal_pm_enter_unarmed()`,
  and the dwc3 read-only DCTL/DSTS/GCTL/DEVTEN line, which prints only at a system
  suspend/resume. `/sys/power/state` is as in int6: no platform suspend_ops, so `mem` falls
  back to s2idle.

## 6. C2 token analysis (record left by the C2 S2 r1 trial)

State on the phone (as reported): the last 6.12 boot (int6-c2s2r1, token 0xc2c20004) left
the record with session LT_ARMED (open) and LITTLE losses (cpu1, cpu3), trial floor
0xc2c20004. The 4.9 bounce kept the page (shown by int6-c2-r2).

`e9810_qm_init()` (drivers/cpuidle/cpuidle-exynos9810.c) at probe, before anything can arm:

1. `e9810_qm_pick()`: both slots valid v4 (magic, slot, seq parity, session LT_ARMED is a
   valid v4 session, known flags incl. LTIMER, reason < E9810_QR_COUNT, CRC). Their
   sequence numbers are one apart, so the result is **TRUSTED**, newest slot.
2. TRUSTED with session != IDLE: `flags |= UNCLEAN`, plus `LTIMER` because the session is
   LT_ARMED (`e9810_qs_lt()`). Reason UNCLEAN unless a reason (the loss) is already
   recorded. The LITTLE loss flags and cpus 0x0a stay in `w`.
3. Token check: 0xc2c20005 > E9810_QM_TRIAL_RETIRED (0xc2b10001) and > floor 0xc2c20004,
   so it is a **one-shot clear**: `flags = 0`, `cpus = 0`, `uptime_ms = 0`,
   `reason = NONE`, `trial = 0xc2c20005`. The `losses` and `boots` counters and the
   consumed drills stay.
4. `session = IDLE`, `boots++`, one commit with read-back (TRUSTED path).
   `e9810_quarantine = 0`.

Log (KERN_WARNING, then KERN_INFO):

```
exynos9810-cpuidle: C2 quarantine: trial token 0xc2c20005 (floor 0xc2c20004): one-shot clear of flags 0x... (...) by the DT
exynos9810-cpuidle: C2 quarantine marker at 0x00000000ff607000: clear (trial token) (seq N, L losses, B boots counted, drills consumed 0x.., trial floor 0xc2c20005)
```

Big-only arming then needs no LITTLE takeover:

- `samsung,c2-little-enable` absent: `e9810_little_c2 = false` (probe logs `LITTLE C2
  disabled (WFI only), ...`). `e9810_arm()` refuses any cluster-0 CPU, and 0xf0 holds none.
- `samsung,c2-little-local-timer` absent: `e9810_little_ltimer = false`. The boot arming
  work calls `e9810_lt_takeover()` only `if (!e9810_lt_tried && e9810_little_ltimer &&
  ...)`, so it never runs: no LT_ARMED write and no `exynos9810_mct_local_takeover()`. Even
  if it ran, its mask is `boot_pending ∩ cluster0 \ {0}`, which is empty for 0xf0.
- `samsung,mct-local-timers` absent on `timer@10040000`: exynos9810-mct-bc never prepares
  L0-L7 (`not requested (no DT samsung,mct-local-timers)`) and prints no local-timer line.
- At 45 s, `e9810_qm_session_arm()` commits session **ARMED** (not LT_ARMED), then cpu4-7
  arm on the arch timer + MCT G0 broadcast. This is the path proven by int6-c2-r2. A clean
  restart (DONE frame / reboot) drains and closes the session to IDLE.

Outcomes other than the expected one:

- **No trusted record** (cold boot or power loss since the S2 r1 run, page overwritten,
  one slot damaged): `trial token 0xc2c20005 not applied: no trusted record ...` plus `C2
  quarantined (all)`. The token is folded into the floor. C2 stays off (WFI) on every boot
  of this pack. Everything else works. The next clear needs a DTB with token 0xc2c20006
  (or root).
- **Floor already at or above 0xc2c20005** (only if this DTB was booted before): `not above
  the trial floor ... ignored`. That is the expected line on every later boot of this pack
  after a clean session close; C2 then arms again, since the record is clear.
- A v3 kernel (c2-runtime 1ac3e6666 or older, for example S1a r2 or drill r2) booted in
  between reads v4 as invalid and rewrites the page as a fresh v3 UNINIT record with floor
  0. The int7 kernel reads v3 slots, finds it trusted and clears it with 0xc2c20005 (above
  floor 0). Do not do this on purpose.

Consequence for a daily baseline: after the token boot, any unclean end of an armed session
(panic, watchdog reset, battery pull, hard lockup) quarantines all C2 on the next boot. This
pack's token cannot clear that again: C2 stays off (safe, WFI) until a DTB with 0xc2c20006
or a root clear.

## 7. Artifacts (gekko)

| File | sha256 |
|---|---|
| `/mnt/ssd/int7/ko/arch/arm64/boot/Image` (build #2 of 563c14555, code f1e9e52b4) | eaad0218e17d5ae6719a22a71b046794c1f6b401cd96f1e035f758e2d9bfae3a |
| `/mnt/ssd/int7/dtb/exynos9810-crownlte-romram-v23a-int7.dtb` | 55c7e4ef69434e27a4038737010b4dfe6a51d1d5bb930b9bb91401cb7da13d8c |
| `arch/arm64/configs/crownlte-int7.config` (= `/mnt/ssd/int7/ko/.config`) | 708df60cbe5ddcdb49c12cf2e9b45d90960c6fd3cac573ddabbdf9a5e19920bf |
| `rom-ram/pack-romram-int7/recovery.img` | 1d5b6512257a0224090fab6f2e3b3b032fad277f3e4131cc5986dac62c19f064 |

Pack: `rom-ram/src/pack-rom-ram.py rom-ram/pack-romram-int7 55c7e4ef...` with
`KO=/mnt/ssd/int7/ko`, `DTB_NAME=exynos9810-crownlte-romram-v23a-int7.dtb`,
`SHIM=bbea9590b`, `RAMDISK=rom-ram/build-32/diagnostic-initramfs.cpio.gz` (82771399:
romram-adb 46a3670, ADB=1, ADB_ROOT=1, EFS_RO_DIR with bt_addr and the Wi-Fi .mac.info),
loader d3101e4a, parent a8198be0, restore RECOVERY 8763860c. The same packer, shim, parent
and ramdisk as int6-c2s2r1. The image holds the device MAC addresses (in the ramdisk):
mode 0600, do not publish. The Image banner is `Linux version 6.12.93-crownlte-diag+`.
The int7 DTS, config and doc commits do not change the Image code.

Build: `make O=/mnt/ssd/int7/ko ARCH=arm64 LLVM=-18 Image`. The build has 73 warnings, all
in `bcmdhd_101_16` and the same kinds as before. W=1 on the touched files:
`exynos-usi.c` 0 warnings; `wl_cfg80211.o` has the same 15 vendor warnings before and
after the header change.

## 8. Test plan (ROM-RAM, standard trial)

Preconditions: the phone is on Lineage (4.9) after the int6-c2s2r1 run with no cold boot or
power-off since, so the record is still in RAM. Boot this pack once, as the first 6.12 boot
after that run. Standard trial: `run-trial.sh <dir> 630` with romram-capture.ps1, then
romram-adb.ps1; Lineage boots; run the checks; then `done.flag` (DONE frame = a clean
restart that closes the C2 session). Read-only throughout, except the HAL enables for Wi-Fi
and BT.

### A. C2 (token boot + big residency)

PASS, in order:

```
exynos9810-cpuidle: LITTLE C2 disabled (WFI only), cluster-0 C2 limit ...
exynos9810-cpuidle: C2 quarantine: trial token 0xc2c20005 (floor 0xc2c20004): one-shot clear of flags 0x... (...) by the DT
exynos9810-cpuidle: C2 quarantine marker at 0x00000000ff607000: clear (trial token) (seq N, ..., trial floor 0xc2c20005)
exynos9810-cpuidle: C2-LOST detector running: every ... ms ...
exynos9810-cpuidle: C2 boot arming of 4-7 at 45000 ms boot time
exynos9810-cpuidle: C2 armed for 4-7 at <t> ms (MCT broadcast ready at <t> ms); armed now 4-7, pending
exynos9810-cpuidle: c2 stats: armed=4-7 lost= deep_off=0 quarantine=none ...   (every 10 min)
... at the DONE reboot:
exynos9810-cpuidle: C2 session drained (restart): every CPU acknowledged leaving C2; record SHUTDOWN (seq N), ...
exynos9810-cpuidle: C2 session: final restart point: closing the record (SHUTDOWN -> IDLE)
```

Must be **absent**: `local timers prepared`, `local timers: takeover`, `MCT local timer takeover`,
any active local timer, `C2 local-timer session persisted` / `LT_ARMED`. (Allowed: the
`samsung,mct-bc-report` line `report: local timers off (not requested ...)`, which is the healthy
state.) Also absent: `C2 armed for` with any of cpu1-3, `C2 quarantined`.

adb, screen off for 2 min or more, two snapshots 60 s apart (c2-runtime.md section 4): cpu4-7
state1 residency ≥ 83 % (int6-c2-r2: 83.5-85.0 %; 4.9: 90-92 %), 20-50 entries/s per big
core; cpu0-3 state1 usage stays 0. `cat /proc/sys/kernel/hardlockup_panic` = 1.

A second boot of the pack after the DONE reboot: `trial token 0xc2c20005 not above the trial
floor 0xc2c20005 ... ignored`, then `clear`, then arming again. This proves the clean close.

### B. Bluetooth (HAL)

Kernel: probe lines of `samsung-bcm43xx-bt`; `USIv2 configured: sw_conf=none ...` for
108400c0 and 109300c0; at 40 s `bt selftest: ... RESULT PASS-NOPOWER` (or
`RESULT SKIP userspace owns BT (rfkill unblocked)` if the HAL was first). Before the first
enable, `bt_reg_on_state` reads `ON (bootloader)`.

```
adb shell 'for r in /sys/class/rfkill/rfkill*; do echo $r $(cat $r/name $r/type $r/state); done'
#   rfkill0 = "bcm43xx Bluetooth" bluetooth ; rfkill1 = phy0 wlan
adb shell cmd bluetooth_manager enable ; adb shell cmd bluetooth_manager wait-for-state:STATE_ON
adb shell dumpsys bluetooth_manager | grep -iE "state|address|name"   # ON, address ..:B5:78, SM-N960F
adb shell cat /sys/devices/platform/bluetooth/bt_reg_on_state         # ON
```

PASS: STATE_ON with the real address. Kernel `power on (BT_WAKE=1, BT_REG_ON=1)` after
`power off from ON (bootloader)`. libbt `Target name = [BCM4361B2]`, `vendor lib fwcfg
completed`. `crownlte.efs_ro=ok` and the efs-ro PASS lines of build-32.

### C. Wi-Fi (HAL scan)

Kernel: the int6 PCIe/DHD lines (`RC0 ready`, `link up`, `0000:01:00.0 [14e4:...]`,
`BCM4361 powered`, `poweroff done`). There is no `wifi selftest:` line any more: the
self-test is not armed.

```
adb shell cmd wifi set-wifi-enabled enabled ; adb shell cmd wifi status   # Wifi is enabled
adb shell cmd wifi start-scan ; sleep 5 ; adb shell cmd wifi list-scan-results   # 2.4 and 5 GHz BSSes
```

PASS: scan results on both bands, and `adb shell dmesg | grep -c "field-spanning write"`
= 0 (the FORTIFY fix; int6 warned on every event with a payload). Then Wi-Fi on + scan with
BT on, and Wi-Fi off/on: BT stays ON.

### D. Suspend S0 driver inert

`adb shell dmesg | grep -iE "suspend-s0|SUMMARY S0|exynos9810-pm|S0a"` prints nothing. The
watchdog lines are as in the C2 run (no `deadline ... installed` from the PM driver).

### E. Unchanged int6 lines

As integration-6.md 5.A (display/SysMMU scan proofs), 5.C (perf, EAS, booster `selftest:
PASS (3/3)`), 5.D (TEE inert) and 5.E (adc/battery/pmic/touch/tmu/s2dos05). The PMIC line
is `pmic selftest: ... latch=on rtc-write=off` (the latch write, section 2).

### Failure signatures

- C2: `C2-LOST`; `C2 detector: cpuN silent for 200 ms in the firmware stage`; `Watchdog
  detected hard LOCKUP on cpu`; rcu stalls; `C2 boot arming of cpuN refused`; `C2
  quarantined` on the token boot; `trial token 0xc2c20005 not applied: no trusted record`
  (the record was lost: C2 off this pack, next token 0xc2c20006); `the armed-session record
  failed its read-back`; big psci_fail > 0; the `c2 stats:` lines stop; `C2 session NOT
  closed` at the DONE reboot. Any LITTLE in an armed list, or a local-timer line, means the
  wrong DTB.
- BT: `expander UNSAFE`, `power on|off ... failed`, `stage=bus|uart|rfkill|power` in the
  self-test, `Fail to find right firmware`, HCI timeouts after `baud_2`, a state stuck at
  `STATE_BLE_TURNING_ON`, `USIv2 configuration readback failed` (the USI merge).
- Wi-Fi: as integration-6.md 5.B, plus any `field-spanning write`.
- USI merge regression on the CMGP I2C wrapper channels (int6 `fixed_i2c`): `USIv2
  configuration readback failed` on an i2c-wrapper node, a missing PMIC/touch/battery
  self-test.

## 9. Risks

- R1: never run in this combination. New at run time: BT HAL traffic (UART 3 Mbaud, expander
  I2C) together with big C2 and the DPU SysMMU. The int6-c2-r2 C2 run had Wi-Fi but not BT.
- R2: the token can be spent without a clear (section 6). Then C2 is off for this pack;
  that is safe, with WFI power on the big cores as in int6.
- R3: one unclean end of a session after the token boot disables C2 for this pack (section
  6). For a daily kernel, plan the next token (0xc2c20006) or a root clear path.
- R4: the c2-s2 code is built in. The LITTLE C2 and MCT local-timer paths are compiled but
  gated by three DT properties that this DTB does not have. They are not reachable without
  a DT change. The root sysfs files (`c2_quarantine_clear`, `c2_drill_rearm`, `c2_disarm`)
  cannot enable LITTLE C2 either: only the loss drill does, and it needs
  `samsung,c2-loss-drill-ms`. The cpuidle self-test needs `samsung,cpuidle-selftest`. Both are
  absent.
- R5: `/sys/power/state` `mem` = s2idle as in int6. If Android enters s2idle, big C2 may be
  armed meanwhile; this already applied to int6-c2-r2. The dwc3 diag line then prints
  (read-only).
- R6: the FORTIFY fix changes only a declaration. `sizeof(struct wl_event_q)` loses the
  one-byte array and its trailing padding (up to 8 bytes), and the allocation still covers
  `offsetof(edata) + datalen`. Every alloc/free size uses the same expression.
- R7: the USI conflict resolution is new code: the combined `no_sw_conf` condition. Both
  paths ran on hardware separately (int6 CMGP I2C channels, BT UART/USI10_I2C).
