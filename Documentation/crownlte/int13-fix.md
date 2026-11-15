# crownlte int13-fix: no battery (B1), NFC bus never probes (B2)

Branch `crownlte-int13-fix` from `crownlte-integration-13` d25685abe (int13 r1, Sol-approved).
Evidence: the first hardware trial of int13 (eff2-r2 = int13 + eff-2, int13 trial DTB +
`samsung,s2idle`), logs in gekko `/mnt/ssd/trials/eff2-r2-hw1/` (private). Build-only: no phone.
The display hang at 256 s is the sleep track's.

| Commit | What |
|---|---|
| 43d13396b | B1: one owner of MAX77705 0x66; the battery monitor and hw-4's G-USBC-IRQ path go through it |
| a70877d15 | B1 follow-up: the new header's comment contained `/*` (clang `-Wcomment`, caught by the full build) |
| 7b8872bed | B2: the NFC bus pins on the right pin controller; every exynos5-hsi2c probe failure logs |
| a6e815760 | `tools/testing/crownlte/dt-bus-check.py`: duplicate I2C clients/dummies and pin groups vs banks |
| (this doc) | `Documentation/crownlte/int13-fix.md` |

## 1. B1 (critical): no battery at all

### Evidence

- `kmsg-serial.txt` (µs):
  - 634554-636374: `crownlte-max77705-pmic 1-0066: ... hw1 selftest: max77705-pmic PASS id=0x05
    rev=0x03 ...`;
  - 886407: `i2c i2c-1: Failed to register i2c client dummy at 0x66 (-16)`;
  - 886425: `max77705-ro-battery 1-0036: error -16: pmic 0x66 busy`;
  - 886515: `probe with driver max77705-ro-battery failed with error -16`.
- No `/sys/class/power_supply` entry.
- `logcat-serial.txt`:
  - `pixel-thermal: Could not find battery in sysfs` / `Failed to initialize sensor map` every 5 s
    (49 times): the thermal HAL exits and IThermal is never registered;
  - `libbinder.ServiceManagerCppClient: Waited one second for android.hardware.thermal.IThermal/default`;
  - `Watchdog: *** WATCHDOG KILLING SYSTEM PROCESS: Blocked in handler on main thread (main) for
    66s`, with the stack `HardwarePropertiesManagerService.nativeInit` <- `<init>`;
  - system_server is killed every ~66 s and boot never completes.

### Root cause

`max77705-ro-battery` (int10) creates **dummy I2C clients** at 0x69 and 0x66 (`devm_i2c_new_dummy_device()`)
only to reserve the addresses: all its accesses are raw SMBus reads on the adapter. hw-1 added the
DT node `pmic@66` (`samsung,crownlte-max77705-pmic`, haptic/LED behind G-HAPTIC/G-LED) on the same
bus. A DT child's client is created when the adapter registers, before any driver probes, so the
dummy at 0x66 returns -EBUSY on **every** boot, whatever the probe order. The battery probe treated
that as fatal.

The checker of section 3 finds the same collision in the hw-3, int11, int12 and int13 DTBs (every
DTB with hw-1's node): broken since int11 merged hw-1. Never seen on hardware before this trial.

### Fix (one owner of 0x66)

`drivers/soc/samsung/crownlte-max77705-pmic.c` is the one owner of 0x66 (its client exists anyway).
New API `include/soc/samsung/crownlte-max77705-pmic.h`:

| Call | What |
|---|---|
| `crownlte_max77705_pmic_present()` | the DT has an available owner node (no bus access) |
| `crownlte_max77705_pmic_id(&id, &rev)` | PMICID1/PMICREV, read and **published at the very start of the owner's probe**, before anything that can defer or fail: 0, `-EPROBE_DEFER` until then, or the owner's read error. The cache is independent of the owner object, so a later deferral of the owner (haptic PWM/pins, only with G-HAPTIC open) never keeps a consumer waiting |
| `crownlte_max77705_pmic_read(reg, &val)` | one read through the owner's client under its `io_lock` (`-EPROBE_DEFER` while unbound) |
| `crownlte_max77705_pmic_usbc_irq_mask(mask, val, &before, &after)` | hw-4's G-USBC-IRQ top-level mask INTSRC_MASK 0x23, through the owner's `mx_update()`: gate, allow-list, read, write if changed, read back, as every owner write |

- **Owner:** a new function id `MX_USBC_IRQ` with the allow-list entry (0x23, 0xff) and the gate name
  "G-USBC-IRQ". Its gate is `samsung,g-usbc-irq-armed` on the MAX77705 USB-C node (hw-4's gate
  property, closed in every DTB), read at probe. G-HAPTIC and G-LED are unchanged; the raw write
  calls stay poisoned after `mx_update()`. Lock order: `mx_owner_lock` -> `mx->io_lock`. Remove
  unpublishes the owner first. New probe line: `0x66 owner: PMIC id 0x.. rev 0x.. shared
  read-only with the battery monitor; G-USBC-IRQ top-level mask closed`.
- **Battery monitor:**
  - with an owner node it never touches 0x66: the ID/REV come from the owner's cache;
  - `-EPROBE_DEFER` only until the owner's first reads (in the trial the owner probed at 0.634 s,
    the battery at 0.886 s, so no deferral in practice);
  - r1 (Sol R1-S1): **the wait is bounded and the battery always registers.** The owner also
    publishes an allocation failure. While the owner has published nothing,
    `driver_deferred_probe_check_state()` ends the wait once the initcalls are done (no modules,
    this config) or after `deferred_probe_timeout` (modules). That condition is global, not about
    the owner (r2, Sol R2-S1): a late owner may still publish. The battery then registers without
    the ID (`owner ID unavailable at battery probe`; `PMIC ID not available from the 0x66 owner
    (...): registering without it`), and its monitor takes the ID from the owner's cache as soon
    as it is published: `MAX77705 PMIC id .. rev .. (owner, published after the battery probe)`;
  - an owner read error is a warning;
  - without an owner node (DTs before hw-1) the old reservation stays, and a busy address is a
    warning, not a failure.

  The PMIC ID is informational: no outcome of it fails the probe. The fuel gauge reads that follow
  still prove the chip answers. The probe line now says where the ID came from: `MAX77705 PMIC id
  05 rev 03 (owner); FG DesignCap ...`. 0x69 keeps its reservation: no DT node there in any DTB
  (checked).
- **hw-4 USB-C driver:** its four 0x66 accesses (PMICREV, INTSRC, INTSRC_MASK read and update,
  all only with G-USBC-IRQ open, closed everywhere) now go through the owner when present
  (`tc_top_read()`, `tc_top_update()`). The MAX77705 write counter still counts the mask writes. An
  interrupt setup that finds the owner not yet probed is retried by the USB-C poll (`irq_pending`)
  instead of failing for the boot. Without an owner node it is the raw hw-4 path.
- **Typec host model:**
  - the shim gains the owner API on the simulated 0x66 bus (gate, read, 3-try write, read back);
  - new scenario `owner_late`: the owner probes after the USB-C driver, the setup waits polling
    with no 0x66 write, then arms with the exact masks and restores them at teardown;
  - 13 scenarios + 20000 storms PASS with the owner (`MODEL_OWNER=1`, default) and on the raw path
    (`MODEL_OWNER=0`); coverage is identical to int13's.

Every write gate is unchanged: G-HAPTIC, G-LED, G-OTG, G-USBC-IRQ, the charger WDT kick opt-in.

## 2. B2: the NFC bus never probes

### Evidence

- `kmsg-serial.txt` 215146: `exynos-usi 108e00c0.usi: USIv2 configured: sw_conf=00000004` (USI08
  set up for I2C).
- 750106-750213:
  - `samsung-pinctrl 10430000.pinctrl: does not have pin group gpp5-0`;
  - `invalid group gpp5-0 in map table`;
  - `could not map group config for "gpp5-0"` (and the same for gpp5-1).
- No `exynos5-hsi2c 108e0000.i2c` line at all; five other buses print `9810 timing: ...`.
- The device is unbound, not in `devices_deferred`, and has no i2c-N: no `/dev/sec-nfc`, no `hw5
  selftest: nfc`.

### Root cause

hw-5's DT fragment put the bus pin group `hw5-hsi2c20-bus-pins` (gpp5-0, gpp5-1, function 2) under
`pinctrl@10430000`, whose banks are gpg0-2 and gpp0-3. gpp5 is a bank of `pinctrl@10830000` (PERIC1),
where 4.9 has it (`hsi2c20_bus = "/pinctrl@10830000/hsi2c20-bus"`, crownlte_eur_open_26.dts:2870)
and where hw-1's S Pen group gpp5-6/7 already lives.

The driver core binds a device's default pins before calling probe:
- `really_probe()` -> `pinctrl_bind_pins()`;
- the map fails with -EINVAL, which `pinctrl_bind_pins()` returns as a "serious error"
  (`drivers/base/pinctrl.c:99`);
- `really_probe()` jumps to `pinctrl_bind_failed` (`drivers/base/dd.c:637/721`). That label skips
  the "probe with driver ... failed" message, and the pinctrl core's lines do not name the device.

So `exynos5_i2c_probe()` never ran. The clock IDs were checked too and are not the cause: the HSI2C
uses `<0xc 0x114>` = USI08 (CLK_PERIC1_BASE + 26) and `<0xc 0xfc>` = GATE_USI08 (+ 2), both in the
6.12 legacy CMU table (`clk-exynos9810-legacy.c:346/453`). The match table already has
`samsung,exynos9810-hsi2c` (five buses use it).

### Fix

- `exynos9810-crownlte-hw5-nfc.dtsi`: the group moves to `&{/soc@0/pinctrl@10830000}`. Values are
  unchanged and equal to 4.9 (function 2, pud 0, drv 0).
- `i2c-exynos5.c`:
  - **every probe failure now logs a line** (`dev_err_probe()`: the audio A1 check/claim, memory,
    the "hsi2c" clock with its errno, a deferral kept as a deferral, enabling `hsi2c_pclk` and
    `hsi2c`, register mapping, interrupt, bus clock setup, adding the adapter);
  - a `late_initcall_sync` check reports every available HSI2C node still unbound after the
    initcalls, including the deferred-probe flush. This covers the class of failure that never
    reaches the probe: `exynos5-hsi2c: not bound after the initcalls: probe failed or deferred
    (devices_deferred), or refused before probe (pinctrl/DMA setup, see the pinctrl lines above)`.

### DT change (int13 DTBs not byte-identical; explained)

Phandle-aware diff (`/mnt/ssd/i13fix-dtb/dtbdiff.py`), int13 vs int13-fix, for the daily, trial,
`-rtc` and `-nfcbl` DTBs alike: 9 differences, exactly the move:
- `/soc@0/pinctrl@10430000/hw5-hsi2c20-bus-pins/{samsung,pins, pin-function, pin-pud, pin-drv}` ->
  absent;
- the same four under `/soc@0/pinctrl@10830000/hw5-hsi2c20-bus-pins` with the same values;
- `/soc@0/usi@108e00c0/i2c@108e0000/pinctrl-0` follows the group.

The byte images differ by the moved node and the phandle numbering. DTBs without hw-5 (int12
daily/trial) rebuild byte-identical. dtc warnings: 33, as int13.

## 3. Duplicate-client and pin-group check: `tools/testing/crownlte/dt-bus-check.py`

`dt-bus-check.py --src <tree> --dtc <dtc> <dtb>...`, exit 1 on any finding:
1. two enabled children of one I2C bus at one address. r1 (Sol R1-S3): the children of an
   `i2c-bus` container when the bus node has one, as `i2c-core-of.c` registers them;
2. every extra client in the source (`devm_i2c_new_dummy_device()`, `i2c_new_dummy_device()`,
   `i2c_new_ancillary_device()`) whose address is a number, a `#define` (also from the headers the
   file includes, same directory or `include/`) or a constant expression of them (`+ - * << >> | &`,
   parentheses: MAX77693's `(0x4A >> 1)` = 0x25). It is matched to its DT nodes by compatible and
   must not collide with a DT child or another dummy on that bus. A call marked
   `i2c-client-check: only-without <compatible>` is skipped when that compatible is present (the
   battery's no-owner branch).

   **Coverage (r1, Sol R1-S4, narrowed):** 49 calls in the tree are checked, one of them in this
   config's drivers (the battery monitor). 45 calls compute their address at run time
   (`client->addr + i`, arrays, variables); they are listed as "not checked" in the output, and
   none of them is in a driver this config builds.
3. every `samsung,pins` entry names a `<bank>-gpio-bank` of its own pin controller.

| Tree / DTBs | Result |
|---|---|
| int13 d25685abe source, int13 daily/trial/-rtc/-nfcbl | **FAIL**: 0x66 collision (DT pmic@66 vs the battery's dummy) and gpp5-0/1 not on pinctrl@10430000, in each; int12 daily and hw3 daily: the 0x66 collision |
| int13-fix source and DTBs (int13 x4, int12, hw5 daily/trial) | **0 findings** |

**Tree audit** (B1's "any other collision"):
- In this config only the battery monitor creates extra clients.
- Raw adapter transfers to another driver's address exist only in two drivers:
  - the battery monitor: reads of 0x25 BC_STATUS (MUIC; not clear-on-read), of 0x69 and of 0x36,
    plus the opt-in WDT kick;
  - the hw-4 USB-C driver: 0x69 OTG reads, and writes behind G-OTG to CNFG_00/02/08/12. The
    battery's kick touches only CNFG_06, so there is no shared read-modify-write register, and
    both are gated.
- Touch, S2DOS05 and NFC transfer only to their own client address.
- Every other I2C client in the int13 DTBs (S2DOS05, PCAL6524, touch, S Pen, grip, sensors, NFC)
  is unique on its bus.

## 4. ROM-RAM note (ramdisk): Android's g1 gadget vs PID1's

**Finding:** the vendor `init.samsungexynos9810.usb.rc:63-69` action (`sys.usb.config=adb &&
sys.usb.ffs.ready=1`) runs about once a second from 11.3 s on, not only after the system_server
restarts:
- line 68 `write /sys/kernel/config/usb_gadget/g1/UDC ${sys.usb.controller}` failed 234 times
  (`UDC core: g1: couldn't find an available UDC or it's busy`, EBUSY);
- the `android_usb` writes fail with EACCES.

**It cannot take the UDC away while PID1's gadget is bound.**
- A UDC binds one configfs gadget at a time, and g1's write fails exactly because
  `crownlte_diag` holds `10c00000.dwc3`.
- PID1 reports `USB stage=gadget-bound errno=0 udc=10c00000.dwc3` at 16, 61, 106, 151, 196 and
  241 s.

There is a window, though. If the UDC is ever re-created (a dwc3 mode change: hw-4's role switch
host -> device, or a dwc3 error recovery), the first gadget that writes its UDC name wins. g1 retries
every second, so it can then grab `10c00000.dwc3` before PID1 rebinds.

**adb loss after ~170 s:** the log does not show a UDC change. It shows netd crashing:
- `crash_dump64` on netd at 135.3 s and 186.8 s;
- `init: Sending SIGKILL to service 'netd'` at 193.3 s, restarted at 193.5 s.

This happens inside the B1 system_server restart chain. adb over NCM depends on netd's
`local_network` table 97 routes, which `adb.sh` re-adds every 10 s; its own `P;` lines were not in
these captures. Most likely the adb loss is a B1 consequence; recheck after B1.

**Proposed overlay (not built):**
- add `/vendor/etc/init/init.samsungexynos9810.usb.rc` to the namespace child's sanitized,
  bind-mounted rc set;
- the copy drops lines 63-69 (the `sys.usb.config=adb && sys.usb.ffs.ready=1` action: android_usb
  plus the g1 UDC write) and any other `g1/UDC` write;
- the rest stays byte-identical. The sha256 of the original and the sanitized copy go into the
  manifest, as for the other sanitized files.

That removes the once-a-second action and the race above. PID1 already owns the gadget (`adb.sh`:
"PID1 owns the USB gadget"). Needs a new ramdisk build: **not built, waiting for your go.**

## 5. Build and tests

Tree a70877d15, `O=/mnt/ssd/i13fix-out` (new, from `crownlte-int13.config`, unchanged and stable
under olddefconfig), `make ARCH=arm64 LLVM=-18`.

- Full Image rc 0; its 73 warnings are all in the vendor `bcmdhd_101_16` Wi-Fi driver (as int13).
  A rebuild after W=1 gives 0 warnings; a re-make compiles nothing.
- W=1 **0/0**: `crownlte-max77705-pmic.c`, `max77705-ro-battery.c`, `exynos9810-max77705-muic.c`
  (all includers of the new header), and `i2c-exynos5.c`.
- Sensor-hub guard `s2`: rc 0.
- DTBs: 8 rebuilt from this tree. int13 daily/trial/-rtc/-nfcbl: 33 dtc warnings, the 9-property
  move of section 2. int12 daily/trial: byte-identical to int13's build. hw5 daily/trial: the same
  move.
- Host tests, all rc 0:

| Test | Result |
|---|---|
| **dt-bus-check** (new) | int13 r0: 14 findings (B1 + B2, also int12/hw3 B1); int13-fix: **0 findings** on 7 DTBs |
| **max77705 typec model** | **13 scenarios + 20000 storms PASS** with the 0x66 owner (incl. new `owner_late`) and **on the raw path** (`MODEL_OWNER=0`); coverage identical to int13 |
| e9810-sleep-test | 139/0 |
| sec-nfc-bl-test | 52,534,941/0 |
| display-model-test / panel-brt-test | 3,078,589/0 / 198/0 |
| shub-tlf, e9810-eint, shub-s3, loglimit, rail-outcome | 84 PASS, 102/0, PASS, PASS, 864/0 |
| audio-pm-model + 6 mutations, A5b r2/r3 | PASS, 15497/0, 34267/0 |
| gen_mdnie | data identical (one header comment line, as before) |

## 6. Artifacts

Kernel build dir `/mnt/ssd/i13fix-ko` (`SHA256SUMS`):

| File | sha256 |
|---|---|
| Image | `3fb50ae8311fbd2bd4ec42931f924acf42c823dfc4f442b3887c7efe35034ce8` |
| config (`crownlte-int13.config`, unchanged) | `00f766de91941537471f1a693fab9605bfa29d127ab31663c3aa9d89b1cfed87` |
| DTB trial `exynos9810-crownlte-romram-v23a-int13` (fixed, packed) | `649e571799975a1f3fa4055773eca88c0c9862de40ae3f21e5927b9eb05951e2` |
| DTB daily `exynos9810-crownlte-int13` (fixed) | `d319d3ba508e206e08936a78e06a7197fd5a6ccdbeecf74550c2bd7b41af12b4` |
| DTB `-int13-rtc` (fixed) | `a7de729071db317395c649b5ee0015b13563f3eb87e3c4fdfee49209249d2a39` |
| DTB `-int13-nfcbl` (fixed) | `f032e10d8b0e1fcbbe4eef798b687e48a6c388bbc8d5315005cfac11f0f7e1d2` |

Pack `rom-ram/pack-romram-i13fix` (shim bbea959, ramdisk build-37 `8c6bdaee...`, parent a8198be0,
restore RECOVERY 8763860c, mode 0600):
- recovery.img `b83c86aec4bb876906b6de7774e8d4b99141a3b412a674d004b67eb98105b6d7` (68149248 bytes);
- manifest.json `b5150466dc549debc19663314abdcb1e5d2e541aefe56e1159f7925c0c5c5e9b`;
- loader `cf0a8f7f...`.

It contains device data: do not publish. PC: `C:\Users\Patrick\tools\trial-romram-20261104\i13fix\`
(`SHA256SUMS`, `PROVENANCE.txt`).

## 7. Trial checklist (`i13fix` pack, int13-fix trial DTB)

- B1:
  - `crownlte-max77705-pmic 1-0066: 0x66 owner: PMIC id 0x05 rev 0x03 ... G-USBC-IRQ top-level
    mask closed`;
  - `max77705-ro-battery 1-0036: MAX77705 PMIC id 05 rev 03 (owner); FG DesignCap ...` and
    `first sample: soc N% ...`;
  - no `Failed to register i2c client dummy at 0x66`;
  - `ls /sys/class/power_supply` = `ac battery usb wireless`;
  - logcat: no `Could not find battery in sysfs`, the thermal HAL (pixel-thermal) stays up,
    `IThermal` registered, no `WATCHDOG KILLING SYSTEM PROCESS`, `sys.boot_completed=1`.
- B2:
  - no `does not have pin group gpp5-*`;
  - `exynos5-hsi2c 108e0000.i2c: 9810 timing: clock=... bus=400000 ...`, a new `i2c-6`;
  - `hw5 selftest: nfc PASS NCI version 0x10, CORE_INIT_RSP ...` (last bytes `45 00 51`, step 2 of
    integration-13.md section 9);
  - `/dev/sec-nfc: ... gate G-NFC-FW closed, G-NFC-BL closed, G-NFC-PWR ...`;
  - no `exynos5-hsi2c: not bound after the initcalls` line for any bus.
- Unchanged: the int13 checklist otherwise (integration-13.md section 7); NFC on still expected to
  be refused with G-NFC-BL closed.
- ROM-RAM: note whether adb over NCM survives past 170 s once system_server no longer restarts
  (section 4).

## 8. Risks

- The battery probe waits for the owner's first reads when the owner node exists. The owner
  publishes them before anything that can defer, and its allocation and read errors are published
  too. r1: while it has published nothing, the wait ends with the initcalls (or
  `deferred_probe_timeout` with modules) and the battery registers without the ID; r2: the
  monitor takes the ID when a late owner publishes it. If the owner driver is not built
  (`CROWNLTE_MAX77705_PMIC=n`), `present()` is false and the old path runs.
- hw-4's G-USBC-IRQ path changes accessor (owner instead of raw) but not semantics. Covered by the
  model, untested on hardware, and closed in every DTB.
- The unbound-controller check runs once at `late_initcall_sync`. A bus that binds later, after a
  long deferral, is reported as "not bound" once although it ends up fine; the message says so.
- The DT move is verified against 4.9 and the bank tables. NFC itself (rail, chip, self-test) is
  still hw-5's first hardware run.

## 9. r1 ledger (Sol R1 on 1e51ff37f)

| # | Finding | Change | Commit |
|---|---|---|---|
| S1 [should] | `crownlte-max77705-pmic.c`: an allocation failure (or a failure before the owner's probe) left the ID cache at `-EPROBE_DEFER`, so the battery deferred forever: B1 again | the owner publishes `-ENOMEM` like its ID read error. The battery bounds the wait with `driver_deferred_probe_check_state()` (initcalls done without modules / `deferred_probe_timeout` with modules), then registers without the PMIC ID and logs it. The battery always registers | 60e89f811 |
| S2 [nit] | `i2c-exynos5.c`: `device_is_bound()` called without the device lock | `device_lock()`/`device_unlock()` around it | 901da64f4 |
| S3 [nit] | `dt-bus-check.py`: children of an `i2c-bus` container never checked, though `i2c-core-of.c` registers them | the container's children are taken when present. Synthetic DTB with two `@50` nodes inside `i2c-bus`: found | b4d894611 |
| S4 [nit] | `dt-bus-check.py`: addresses given as constant expressions (`(0x4A >> 1)`) were skipped | `#define`s, also from included headers, and constant expressions are resolved; run-time addresses are listed as not checked; the coverage claim in section 3 is narrowed | b4d894611 |

**r1 build and tests** (tree b4d894611; no DT change, all int13-fix DTBs unchanged since r0):
- W=1 **0/0**: `crownlte-max77705-pmic.c`, `max77705-ro-battery.c`, `i2c-exynos5.c`.
- Image (incremental) 0 warnings; a re-make compiles nothing; S2 guard rc 0; config unchanged.
- Host tests all rc 0, as r0:
  - dt-bus-check: 0 findings on the 7 fixed DTBs, 14 on int13 r0 (unchanged), 1 on the S3
    synthetic DTB;
  - typec model 13 scenarios + 20000 storms PASS, with the owner and on the raw path;
  - e9810-sleep 139/0, sec-nfc-bl 52,534,941/0, display model 3,078,589/0, the rest as section 5.

**r1 artifacts:**

| File | sha256 |
|---|---|
| Image (`/mnt/ssd/i13fix-ko-r1`) | `c6d1dc301b28ec4ab197b201c8a7be972d94d7b840a4dcd27a198dae404de700` |
| config | `00f766de...` (unchanged) |
| DTBs | unchanged: trial `649e5717...`, daily `d319d3ba...`, `-rtc` `a7de7290...`, `-nfcbl` `f032e10d...` |
| `rom-ram/pack-romram-i13fix-r1` recovery.img (68149248 bytes) | `83514e2bf8ed3b2e92ffaaad48c7b6f07b02dd15e1111d1853dc938db897d7a4` |
| manifest.json | `68d67184466b2698f68551a96b12096a69a1d381d80bd5527b2f05743624e8c4` (loader `6011b2a7...`) |

PC: `trial-romram-20261104\i13fix-r1\` (`SHA256SUMS`, `PROVENANCE.txt`). The r0 `i13fix` pack is
superseded. The trial checklist is section 7, unchanged.

## 10. r2 (i13fix hardware result; Sol R2 approved c03158a65)

i13fix r0 on hardware: B1 PASS (battery 69% Charging, adc and battery selftests PASS, thermal
HAL up, `sys.boot_completed=1`, 26 sensors, Wi-Fi and BT on). B2 PASS for the bus
(`/dev/sec-nfc`); the NFC selftest's `CORE_RESET -6` is a chip wake issue, now hw-7.

### Ledger

| # | Finding | Change | Commit |
|---|---|---|---|
| HW [daily driver] | `charger wdt kick on: NOT kicking, kicks=8 stops=1 ..., reason: charger NTC hot`: the int10 kick stopped at a charger NTC >= 44.0 C (trial: stopped at 82.9 s with chg 44.1 C, batt 35.0 C, USB 450 mA, CC 450 mA; the selftest later read 44.8 C), so the watchdog ended charging ~80 s later in normal use. 4.9 has no such stop. It kicks on every health poll, and its only charger-NTC rule (`sec_bat_check_afc_temp()`, 46.0 C / 44.0 C) limits HV (AFC/QC) and PD >= 14.5 W inputs to 1000/1700 mA or 1800/2100 mA, never a 5 V input. Its battery rules also differed from int10's (int10 stopped below 10.0 C, where 4.9 charges) | the kick policy is now 4.9's state machine, one poll at a time: `mx_kick_t49()` on 4.9's own variables with the crownlte DT values. It stops only where 4.9 has charging off, and where 4.9 limits current it requires the charger setting within the limit. Recovery as 4.9: the health, swelling, cold-tier, unplug and attach transitions, and the restart of an expired watchdog (CNFG_00 CHG off/on) behind the new closed owner gate G-CHG-RESTART. Thresholds and the one deviation: `power-gates.md`, "Temperature policy = 4.9" | 218760765 |
| R2-S1 [nit] | `max77705-ro-battery.c`: "owner never probed" is not guaranteed; `driver_deferred_probe_check_state()` is global, so the battery can register before a late owner publishes, and the ID never refreshed | the source reads `owner ID unavailable at battery probe`; the monitor takes the ID from the owner's cache once published (`owner, published after the battery probe`, logged once); section 1 and section 8 reworded | 84195f4e8 |

What 4.9 does at a charger temperature of 44.8 C on USB: nothing. With a 5 V input, the battery
NTC alone decides. The r2 driver keeps kicking there, at any charger NTC reading inside its
table. A charger NTC outside the table (open or short) still stops the kick.

**Recovery and the closed gate.** The kick resumes on the first poll where 4.9 would charge
again. A stop shorter than ~80 s therefore recovers as on 4.9. After a longer stop the watchdog
has expired (CHG_DTLS 0x0B), and only 4.9's restart brings charging back:
`samsung,charger-wdt-restart` (G-CHG-RESTART). It is **closed in every DTB**, as every new gate
is, so until the owner opens it a long overheat, cold or swelling stop needs a replug, as in
int10. To open it, add `samsung,charger-wdt-restart;` next to `samsung,charger-wdt-kick;` in
`battery-monitor@36`.

**Test.** `tools/testing/crownlte/kick49-test.py` (added to the host suite) compiles the
driver's own `mx_kick_t49()`/`mx_kick_t49_limit()` and runs them against a model of 4.9's
`sec_battery.c`:
- 9 fixed scenarios, first the trial case (batt 35.0 C, charger 44.8 C, 450 mA: kicks), plus
  charger NTC alone up to 70.0 C, the 41.0/39.0 C swelling, swelling recharge 4000 to
  4150 mV, overheat recovery into swelling, cold recovery with a low-swelling recharge, the
  cold tier with CC 1000 mA, unplug and replug in swelling, and wireless;
- 1.2 million random polls (4000 sequences, plug/unplug, wired/wireless, CC 450-1500 mA,
  input 425-650 mA): **0 mismatches**;
- 8 mutations are all caught: swelling block 42.0 C, no NOT_CHARGING reset, mix input 435 mA,
  no detach reset, the old charger NTC 44.0 C rule, cold recovery 21.0 C, wireless overheat
  50.0 C, no 4150 mV full proxy.

**r2 build and tests** (tree 84195f4e8):
- W=1 **0/0** on `max77705-ro-battery.c` (the only source file changed);
- Image (incremental) rc 0 with 0 warnings; a re-make compiles nothing; S2 guard rc 0; config
  `00f766de...` unchanged;
- DTBs rebuilt **byte-identical** to r1 (no DT change);
- host suite all rc 0: kick49 PASS (above); dt-bus-check 7 DTBs / 0 findings; typec model
  13 + 20000 storms PASS with the owner and raw; e9810-sleep 139/0; sec-nfc-bl 52,534,941/0;
  display 3,078,589/0; panel-brt 198/0; e9810-eint 102/0; rail-outcome 864/0; loglimit,
  shub-tlf 84 PASS, shub-s3; audio-pm-model PASS + 6 mutations caught; A5b r2 15497/0,
  r3 34267/0. The gen_mdnie comparison differs only in one header comment line, as before.

**r2 artifacts:**

| File | sha256 |
|---|---|
| Image (`/mnt/ssd/i13fix-ko-r2`) | `3be71848a2c7f4d9e0c8567f8c6ca0b881d1fdb07a703da399e61eed58bb9726` |
| config | `00f766de...` (unchanged) |
| DTBs | unchanged: trial `649e5717...`, daily `d319d3ba...`, `-rtc` `a7de7290...`, `-nfcbl` `f032e10d...` |
| `rom-ram/pack-romram-i13fix-r2` recovery.img (68149248 bytes) | `ff2e60fcf347d50774316aff7039a10f388bf0bf5a29b3580edb5aa4aff16f51` |
| manifest.json | `467b4a6594ae3d0e89e418e6ce4735c3a6a043c00ebcc8d66a77746ada1e51ba` (loader `0cdb3761...`) |

The ramdisk is build-37, unchanged. PC: `trial-romram-20261104\i13fix-r2\` (`SHA256SUMS`,
`PROVENANCE.txt`). Supersedes i13fix-r1.

**r2 trial checklist** (in addition to section 7):
- `charger wdt kick enabled: ... while 4.9 would charge (off: batt >= 50.0 C until <= 45.0 C,
  ...; no charger-NTC stop) ... charger restart (G-CHG-RESTART) closed`;
- while charging over USB with a warm charger NTC (44-46 C, as in r0), no `charger wdt kick:
  stopped`, and the selftest line reads `kicking ... restarts=0/0 (G-CHG-RESTART closed)`;
- no `chg_dtls b` / `wdt-expired` while the battery stays between 10.0 and 39.0 C with an
  input (4.9's swelling band ends there);
- `MAX77705 PMIC id 05 rev 03 (owner)` as before (the late path should not appear).

## 11. r3 ledger (Sol R3 on 37d4505b7: CHANGES; R2-S1 resolved, the refresh race-free)

| # | Finding | Change | Commit |
|---|---|---|---|
| S1 [blocker] | the 80/75 C high limit read the battery NTC; crownlte 4.9 has `battery,usb_thermal_source = <2>`, so `sec_bat_temperature_check()` takes OVERHEATLIMIT from the USB connector NTC and holds it while USB > 75 C (battery 35 C with USB 85 C kept kicking) | OVERHEATLIMIT on the USB NTC (ch1) in 4.9's order: USB >= 80.0 C sets it; kept while USB > 75.0 C; then the battery rules (>= 50.0 C OVERHEAT; recovery only at 5.0..45.0 C). The kick needs a wired, fresh, in-table USB NTC reading, as for the battery and charger NTCs. Model and test: independent USB temperature (scenarios USB 85/76/74 C, USB 81 C with a 47 C battery, a battery at 85 C alone; random USB walks and jumps) | 65a7a4f4d |
| S2 [blocker] | stopping kicks at 4150 mV did not enforce 4.9's swelling voltage: 4.9 writes CV 4150 mV first, here the charge could go on towards 4350 mV until the watchdog expired | a swelling top-up is allowed only with the charger's CV already <= 4150 mV. CV is 4350 mV here, so in the swelling zone (>= 41.0 C or <= 5.0 C, until 39.0..10.0 C) charging resumes only when the temperature recovers: stricter than 4.9, no write. The swelling full is the charger's FULL, as 4.9; the 4150 mV VCELL proxy is gone, from the driver, the model and the doc (the power-gates.md claim is removed). A CV write is listed as a possible later gate, G-CHG-CV | 65a7a4f4d |
| S3 [doc] | "4.9 kicks every poll" is wrong | power-gates.md "When 4.9 kicks": 4.9 kicks only when the charger's HEALTH is read, from `sec_bat_voltage_check()` on each monitor poll (10 s awake, 30 s asleep by its alarm), not without an input, after the 2nd full, or in a bad battery health. The driver follows 4.9's monitor sequence (every poll the recharge; every 30 s full poll the safety timer, temperature, swelling and full checks) and kicks every 10 s. **Found on the way: this monitor does not run in suspend, and the int13 stack suspends on a wall charger, so a suspend longer than ~80 s while charging ended the charge where 4.9's 30 s alarm kicked.** Fixed: a wakeup source (`max77705-chg-wdt`) is held while the kick goes on (and with G-CHG-RESTART open while a 4.9 temperature stop waits). Cost: no system suspend while charging | 65a7a4f4d |
| parity | safety timer, end of charge, SIOP, slate/store mode | power-gates.md "Further 4.9 parity" (what 4.9 does, what 6.12 does, harm, plan). Implemented without writes: **4.9's safety timer** (3 h at 2850 mA scaled by the charging current, i.e. 19 h at 450 mA; 1.5 h after a recharge; stands still with the new `battery/lcd` = 1, 4.9's `BATT_EVENT_LCD`; restarted by 5 full polls of discharge, by swelling and at unplug; expired: charging off until unplug, as 4.9) and **4.9's full** (the charger's done with VCELL >= 4250 mV at 100 %): with G-CHG-RESTART open the kick stops there and 4.9's recharge at <= 4280 mV sets CHG again through the restart; closed, the charger's own termination and restart run (stopping there without the restart would leave the battery unrecharged). Gated, not implemented: SIOP current limits and 4.9's topoff currents (G-CHG-CURRENT), slate and store-mode BUCK_OFF (G-CHG-MODE), swelling CV (G-CHG-CV). None of the missing pieces can overcharge (CV 4350 mV, the charger terminates by itself) or charge forever (the safety timer is now there) | 65a7a4f4d |

**Model** (`kick49-test.py`): the USB NTC, 4.9's poll cadence (10 s / 30 s full polls), the safety
timer compared to the millisecond at every poll, full and recharge with the gate open and closed,
`battery/lcd`, no 4150 mV full proxy. 16 scenarios and 1.65 million random polls (60 long
sequences of 7500 polls reach the timer expiry): **0 mismatches**. `kick49-mutants.sh`: **19 of 19
mutations caught**, new: S1 high limit on the battery NTC, no USB hold, recovery at the USB NTC;
S2 no CV rule, the old 4150 mV proxy; timer without the screen, without the discharge restart,
recharge 3 h, no current scaling; checks every poll; full stop with the gate closed; recharge at
4200 mV. Not in the host test: the USB-NTC usability check and the wakeup source (both in
`mx_kick_check()`/`mx_kick_supervise()`, reviewed in the source).

**r3 build and tests** (tree 65a7a4f4d):
- W=1 **0/0** on `max77705-ro-battery.c`;
- Image (incremental) rc 0, 0 warnings; a re-make compiles nothing; S2 guard rc 0; config
  `00f766de...` unchanged; DTBs rebuilt byte-identical to r1/r2 (no DT change);
- host suite all rc 0 (section 10's set, plus kick49 and kick49-mutants above).

**r3 artifacts:**

| File | sha256 |
|---|---|
| Image (`/mnt/ssd/i13fix-ko-r3`) | `5fc5fb2dbe553dafc689d65bc5267deeb1424ab8642e0d1d76e9c596f51d8414` |
| config | `00f766de...` (unchanged) |
| DTBs | unchanged: trial `649e5717...`, daily `d319d3ba...`, `-rtc` `a7de7290...`, `-nfcbl` `f032e10d...` |
| `rom-ram/pack-romram-i13fix-r3` recovery.img (68149248 bytes) | `6f70986d0ab8b90ca25bf9a9f7a7c3a66e388e4e96cd42bf948fe1d9ffdd043f` |
| manifest.json | `c6977cf2f3e79b55e9f6dd87d131d3d730da81907d3d28f94355ae556459c00b` (loader `940e574c...`) |

The ramdisk is build-37, unchanged. PC: `trial-romram-20261104\i13fix-r3\` (`SHA256SUMS`,
`PROVENANCE.txt`). Supersedes i13fix-r2.

**r3 trial checklist** (in addition to sections 7 and 10):
- probe: `charger wdt kick enabled: ... USB NTC >= 80.0 C until <= 75.0 C, ... safety timer; no
  charger-NTC stop ... awake while kicking; charger restart (G-CHG-RESTART) closed`;
- `/sys/kernel/debug/wakeup_sources` (or `/sys/class/wakeup/`): `max77705-chg-wdt` active while
  charging, inactive unplugged; screen off on a wall charger for > 2 min: no `chg_dtls b`, and the
  kick count keeps rising;
- `/sys/class/power_supply/battery/lcd` exists (0, or what the framework writes);
- `battery/usb_temp` sane; no `USB NTC not usable` stop.

## 12. r4 ledger (Sol R4 on fe3ea1393: CHANGES; R3 S1-S3 resolved)

Owner decision: the wakeup source while charging stays the default; S-RTC and G-CHG-RESTART go
to the owner after int14.

| # | Finding | Change | Commit |
|---|---|---|---|
| S4 [should] | temperature stops did not restore the safety timer; 4.9's `sec_bat_set_charging_status()` restores `expired_time` and clears `prev_safety_time` on NOT_CHARGING (`sec_battery.c:1163`), so a daytime session plus a temperature stop could end an overnight charge 4.9 allows | `t49_set_status()` resets on every change to NOT_CHARGING/DISCHARGING, as 4.9. Audit of all 28 callers (power-gates.md "Timer resets on status changes"): temperature, timer expiry, input OV/UV, battery missing, CISD VBAT_OVP and the detach now go through it in the driver and the model; VSYS_OVP (SYSOVLO interrupt), store mode, test modes and the CHGINT full status are not reachable on 6.12. New in the 4.9 state: `sec_bat_ovp_uvlo()` OV/UV (with 4.9's sticky UV), `sec_bat_battery_cable_check()`, the CISD overvoltage latch (VCELL > 4400 mV on 2 polls: off until unplug). Model: a fresh 19 h after 15 h of charging and an overheat, and the same after cold, swelling, input UV/OV and a missing battery | 52f80f94d |
| S5 [should] | nothing on Lineage writes `battery/lcd`, so the timer never stood still | the timer's screen state comes from the sleep-2 display power notifier (`exynos9810_display_register_notifier()`, as the touchscreen), with `exynos9810_display_is_on()` while no event has come. No display power control (old DT, failed probe, `-ENODEV`): unknown = on, the timer never runs out, so it can never end a charge 4.9 allows (choice documented: that configuration loses only 4.9's never-ending-charge protection; the charger's termination and CV still bound the charge). `battery/lcd` is a read-only diagnostic (`1`, `0`, `1 unknown`). Model: 40 h with the screen on, 40 h unknown (no expiry), 17 h on then off (expiry 19 h after the screen off) | 52f80f94d |
| S6 [nit] | with G-CHG-RESTART open, the wakeup source was kept after a permanent kick fault (`kick_dead`) | kept only after a recoverable 4.9 policy stop (`kick_policy_stop`: temperature or a 4.9 limit) with an input; never after `kick_dead`, sensor/read/register faults, the safety timer, CISD overvoltage, a missing battery or the full | 52f80f94d |

**Model and tests:** `kick49-test.py` 25 scenarios and 1.65 million random polls (now with input
OV/UV, battery removal, VCELL up to 4410 mV and the display state on/off/unknown; every stop reason
reached, the safety timer expiry included): **0 mismatches**. `kick49-mutants.sh` **25 of 25**
caught (new: the temperature stop keeps the timer, no status reset, unknown display counts, no CISD
latch, UV not sticky, missing battery ignored). Not in the host test (reviewed in the source): the
notifier and its `is_on()` fallback, and S6's clause in `mx_kick_ws()`.

**r4 build and tests** (tree 52f80f94d): W=1 **0/0** on `max77705-ro-battery.c`; Image
(incremental) rc 0, 0 warnings; a re-make compiles nothing; S2 guard rc 0; config `00f766de...`
unchanged; DTBs byte-identical to r3; host suite all rc 0 (24 entries).

**r4 artifacts:**

| File | sha256 |
|---|---|
| Image (`/mnt/ssd/i13fix-ko-r4`) | `8b9cb2a05903cbb2d7389ba9a4d61fcb987a8dfbf3fdd4e9936fdbfa45948798` |
| config | `00f766de...` (unchanged) |
| DTBs | unchanged: trial `649e5717...`, daily `d319d3ba...`, `-rtc` `a7de7290...`, `-nfcbl` `f032e10d...` |
| `rom-ram/pack-romram-i13fix-r4` recovery.img (68149248 bytes) | `486a92f8dc626bc771212475497aaf8d92513213b8e1f7c76158147e2a18518d` |
| manifest.json | `1158547f316661dcb90f8a7584b506707a9e2a0ea5c730fcead8aad1e2995d68` (loader `aa73a482...`) |

The ramdisk is build-37, unchanged. PC: `trial-romram-20261104\i13fix-r4\` (`SHA256SUMS`,
`PROVENANCE.txt`). Supersedes i13fix-r3.

**r4 trial checklist** (in addition to sections 7, 10 and 11): no `no display notifier` line;
`cat /sys/class/power_supply/battery/lcd` follows the screen (1 on, 0 off; `1 unknown` only
before the display power control reports); a temperature stop and its recovery are logged
(`charger wdt kick: stopped: battery ...` / `resumed`).

## 13. r5 ledger (Sol R5 on 939e8d959: CHANGES; R4 S4-S6 resolved)

| # | Finding | Change | Commit |
|---|---|---|---|
| S7 [should] | the detach cleared the CISD state but kept `ab_vbat_check_count`: one sample above 4400 mV before an unplug and one after latched charging off | 4.9 zeroes the count at the detach (`sec_battery.c:3974`) and in every `sec_bat_set_charge()` other than CHARGING (`:993`); `t49_set_charge()` mirrors the latter and the detach does both, as 4.9. Regression: one high sample, unplug, one high sample: charging goes on | dc187ed35 |
| S8 [should] | the NOT_CHARGING branch counted but never set the CISD state; 4.9 sets it there without a stop, and it then suppresses the stop from CHARGING until unplug | `t49_cisd_check()` follows `sec_bat_cisd_check()` branch by branch; the detection state (`cisd.state`) and the stop (`is_vbatovlo`, health VBAT_OVP) are separate fields. Regression: an overheat with two high samples, recovery, high samples again: charging goes on; after an unplug it latches again | dc187ed35 |
| audit | the whole CISD/ab_vbat path | power-gates.md "CISD battery overvoltage, audit against 4.9": every reset site (the detach; every non-CHARGING `sec_bat_set_charge()`, now with 4.9's mode on every charging-off path, including the overheat's BUCK_OFF -> CHARGING_OFF below 4150 mV), every branch by status, and the interaction with the safety timer and recharge (VBAT_OVP restores the timer and ends a recharge). Model: one attribute per 4.9 variable (`charging_mode`, `charger_mode`, `charging_block`, `swelling_mode`, `current_event`, `is_vbatovlo`, `cisd.ab_vbat_check_count`, `cisd.state`); detach and attach as `sec_bat_cable_work()` | dc187ed35 |

**Model and tests:** `kick49-test.py` 30 scenarios (+5: S7, S8 with the re-latch after unplug, a
high sample with the swelling stop, the overheat buck transition, VBAT_OVP during a recharge) and
1.65 million random polls: **0 mismatches** (kick and safety timer value at every poll).
`kick49-mutants.sh` **30 of 30** (+5: the detach keeps the count (r4's bug), the detach keeps the
state, NOT_CHARGING sets no state, NOT_CHARGING stops, `sec_bat_set_charge()` keeps the count).
Equivalent, so not mutants: the detach's explicit count reset alone (its CHARGING_OFF resets too, as
in 4.9) and the overheat buck transition's reset (the count is 0 below 4150 mV).

**r5 build and tests** (tree dc187ed35): W=1 **0/0** on `max77705-ro-battery.c`; Image
(incremental) rc 0, 0 warnings; a re-make compiles nothing; S2 guard rc 0; config `00f766de...`
unchanged; DTBs byte-identical to r4; host suite all rc 0 (24 entries).

**r5 artifacts:**

| File | sha256 |
|---|---|
| Image (`/mnt/ssd/i13fix-ko-r5`) | `08e603fc2e6f5baddb379501a0614d6dc071632fee583bc392d2cfcd4bff2aac` |
| config | `00f766de...` (unchanged) |
| DTBs | unchanged: trial `649e5717...`, daily `d319d3ba...`, `-rtc` `a7de7290...`, `-nfcbl` `f032e10d...` |
| `rom-ram/pack-romram-i13fix-r5` recovery.img (68149248 bytes) | `a1b8efb125c95938e6e0a91989e21b353564307c34d176a3553d506c340a1ef5` |
| manifest.json | `bbbcf2c366df35a196b499ae40fbc9035d0796268e3e314559983b3f1d6cb8b5` (loader `51fcac00...`) |

The ramdisk is build-37, unchanged. PC: `trial-romram-20261104\i13fix-r5\` (`SHA256SUMS`,
`PROVENANCE.txt`). Supersedes i13fix-r4. Trial checklist: sections 7 and 10-12, unchanged (a
VBAT_OVP needs VCELL > 4400 mV, which a healthy charge at CV 4350 mV does not reach).

**Branch for int14:** crownlte-int13-fix, from c03158a65 (Sol R2 approved) on: r2 218760765,
84195f4e8, 37d4505b7; r3 65a7a4f4d, fe3ea1393; r4 52f80f94d, 939e8d959; r5 dc187ed35 + the
r5 doc commit. Code commits touch only `max77705-ro-battery.c` and `tools/testing/crownlte/kick49-*`;
the others are Documentation only. No DT change since r1.
