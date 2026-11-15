# crownlte hardware stage hw5: NFC (G-NFC-FW, G-NFC-PWR) and the PCAL6524 owner

Branch `crownlte-hw-5` from e39d45008 (hw4 r2, Sol-approved). Build only; nothing here has run on
the phone.

| # | Item | Result | Hardware writes | Gate |
|---|---|---|---|---|
| 1 | PCAL6524 expander: one owner, BT and NFC consumers | done | expander OUT/CFG bits of claimed pins only | - |
| 2 | NFC `/dev/sec-nfc` (4.9 ABI) on USI08 | done | expander VEN/FIRM; SoC USI08/HSI2C, CLKOUT1 | **G-NFC-FW** closed (refused) |
| 3 | NFC rail VDD_NFC_1P8 (S2MPS18 LDO38) | read; switch-on gated | none while closed | **G-NFC-PWR** closed |
| 4 | eSE / SIM | documented only | none | TEE track |
| 5 | self-test (DT opt-in, trial DTB) | done | NCI CORE_RESET/CORE_INIT in normal mode | - |

**Most important finding:** the vendor HAL enters bootloader mode on every start (section 2.1), so
with G-NFC-FW closed the vendor HAL cannot bring NFC up. The kernel side is complete; turning NFC
on in Settings needs an owner decision on G-NFC-FW (section 2.4); section 2.5 shows how to read the
chip firmware version on 4.9 first. r1 = Sol R1 S2-S7 (section 10).

## 1. PCAL6524 expander: one owner

The expander at 0x22 on hsi2c@10930000 drives BT_REG_ON (P0_7), NFC FIRM (P1_1), NFC VEN (P1_3),
the wireless charging enable and the DP switch. Until hw5 the Bluetooth driver was its only
writer. `drivers/soc/samsung/crownlte-pcal6524.c` (`CONFIG_CROWNLTE_PCAL6524`) is now its owner
(DT `compatible = "samsung,crownlte-pcal6524"` on `gpio@22`, `samsung,exp-pins = <7 9 11>`); the
B1 safety logic moved there unchanged in substance and generalised from "bit 7 of port 0" to the
allowlist:

- no gpiochip (the `gpio-controller` property is deleted): nothing else, userspace included, can
  drive a pin; consumers claim each pin exclusively by name (`crownlte_exp_claim()`);
- the only writes are output port N and configuration port N of a claimed pin, one bit,
  read-modify-write, each read back (`crownlte_exp_set()`; output port first, as 4.9);
- before and after every write all 49 readable registers are re-read and compared with the probe
  baseline (expected output/configuration per port), and every allowlisted output pin must read
  the level it drives; any failed read or difference latches the expander "unsafe" (no writes
  until reboot);
- write transfer errors: one per 10 min tolerated, then every write held back 30 s doubling to
  5 min (never a per-boot end); the pin of a failed transfer is "uncertain": its latch is ignored
  by the baseline comparison, but its physical level is still checked against the actual output
  latch (r1 S2), and only a later validation (also of a no-change request) settles it;
- at probe nothing is written; an allowlisted pin with inverted input polarity, an open-drain port,
  or (as an output) a level different from its output is refused (that pin only).

**Bluetooth** (`drivers/misc/samsung-bcm43xx-bt.c`) claims P0_7 and drives it only through the
owner; states (OFF / ON / ON (bootloader) / UNKNOWN), BT_WAKE handling, the self-test and the
logs are kept (the owner calls BT back right before its first P0_7 write to set UNKNOWN and raise
BT_WAKE, as before). One deliberate change: a P0_7 anomaly at probe now refuses P0_7 only
instead of latching the whole expander, so NFC is not disabled by a BT pin problem (BT is unusable
in both cases).

## 2. NFC: `drivers/misc/crownlte-sec-nfc.c` (`CONFIG_CROWNLTE_SEC_NFC`)

**4.9:** `drivers/nfc/sec_nfc.c`, DT `sec-nfc@27` on `hsi2c@108E0000`: `sec-nfc,ven-gpio =
<&pcal6524 11>` (P1_3), `firm-gpio = <&pcal6524 9>` (P1_1), `irq-gpio = <&gpa1 2>`,
`clk_req-gpio = <&gpa2 6>`, `clocks = <OSC_NFC (920)>` "oscclk_nfc", `nfc_pvdd = "VDD_NFC_1P8"`,
`nfc_ap_clk`, `ldo_control`. Chip: S3NRN82 (vendor `sec_s3nrn82_firmware.bin`).

### 2.1 What the vendor HAL uses (checked in the vendor image)

`/vendor/lib64/nfc_nci_sec.so` + `android.hardware.nfc-service.sec`, config
`/vendor/etc/libnfc-sec-vendor.conf`: `POWER_DRIVER = TRANS_DRIVER = "/dev/sec-nfc"`,
`WAKEUP_DELAY=20`, `SLEEP_TIMEOUT=1000`, `FW_UPDATE_MODE=0`, firmware
`/vendor/firmware/nfc/sec_s3nrn82_firmware.bin`; init: `chown nfc nfc /dev/sec-nfc`, 0660.
Disassembly (llvm-objdump):

| ioctl | value | HAL function |
|---|---|---|
| SET_MODE | 0x40045301, arg 0/1/2 | `device_set_mode()`; the ioctl result is checked (`cbnz w0` at 0xd618) |
| SLEEP | 0x40045302 | `device_sleep()`, `hal_sleep` |
| WAKEUP | 0x40045303 | `device_wakeup()` |

No GET_MODE, SET_NPT_MODE or DEBUG. **`device_open()` calls `device_set_mode(2)` (bootloader)
unconditionally right after opening the device** (0xd488), and the open/post-init/firmware state
machines (`nfc_hal_open_sm` 0x12f3c, `nfc_hal_postinit_sm` 0x13d8c, `nfc_hal_fw_sm`) enter mode 2
again to read the bootloader version and, when the image differs, update the chip firmware
(bootloader commands 0x02/0x04/0x05 seen at the `nfc_fw_send_cmd` call sites).

### 2.2 Driver

- I2C 0x27 on USI08 (DT: PERIC1 SYSREG +0x102c SW_CONF = I2C, wrapper `usi@108e00c0`, HSI2C
  `i2c@108e0000` SPI 432, gpp5-0/1 function 2, USI08 276 / GATE_USI08 252, 400 kHz).
- `/dev/sec-nfc` misc device; `open` (busy unless off), `release` (off), `read`/`write`/`poll`
  exactly as 4.9 (512-byte buffer, 260-byte message limit, the SKIP/NONE/INT/READ_TIMES interrupt
  counting, -ERESTART on -EREMOTEIO; `poll` in mode off returns EPOLLERR where 4.9 returned
  -ENODEV cast to a mask).
- ioctls as 4.9: SET_MODE, SLEEP, WAKEUP, SET_NPT_MODE, DEBUG; GET_MODE was not handled by 4.9
  either (-ENOIOCTLCMD).
- Data IRQ gpa1-2 rising, threaded; level checked (`irq-gpios`); 2 s wakeup event per interrupt
  (4.9 wake_lock_timeout); wake-enabled while powered.
- CLK_REQ gpa2-6 both edges: OSC_NFC (legacy CMU vclk OSC_NFC = CLKOUT1, id 920) follows the
  request while the chip is powered; unlike 4.9 a request already high when control starts is
  honoured (4.9 waited for the next edge).
- **Pins (4.9 levels):** VEN 0 = powered (`SEC_NFC_PW_ON = 0`), 1 = off; FIRM 1 = high.
  `SET_MODE` (4.9 `sec_nfc_set_mode()`): VEN off, FIRM low (FIRM high only for bootloader),
  20 ms, VEN on, clock control, 10 ms. A failed pin write never raises VEN with FIRM unknown: the
  chip is switched off and the error returned. Probe drives VEN off and FIRM low as outputs (4.9).
- **FIRM = wake line** (4.9 `pdata->wake = pdata->firm`): WAKEUP drives FIRM high and holds the
  wakeup source, SLEEP drives it low and releases it, both outside bootloader mode (4.9); every
  normal-mode VEN rise is preceded by FIRM low.
- Suspend refused in bootloader mode (4.9). Remove/shutdown switch the chip off.
- r1: one open at a time (an open reservation, independent of the power mode; 4.9 refused a
  second open only while powered); `poll` is ready whenever the interrupt count reached
  READ_TIMES (4.9: only when exactly equal); every pin request goes to the owner (a transient
  write error is retried by the next request, only a pin refused by the owner or an unsafe
  expander fails permanently); a VEN off that was not validated leaves the power state unknown
  and every later SET_MODE OFF, NPT OFF (which now returns the error), open, close, remove or
  shutdown retries it.
- 4.9's `exynos_smc(0x83000032)` at probe (eSE SPI to the secure world) is not made (section 4).

### 2.3 Gate G-NFC-FW (DT `samsung,g-nfc-fw-armed` on the NFC node; absent)

Closed: `SET_MODE` 2 (bootloader: FIRM high at the VEN rise) and `SET_NPT_MODE` ON (VEN on, FIRM
high 20 ms later; not verified to be after the boot strap sample) return -EPERM and log "refused:
gate G-NFC-FW closed"; the chip state is unchanged. NPT OFF is allowed. Open: 4.9 behaviour.

### 2.4 Consequence and options (owner decision)

With G-NFC-FW closed the vendor HAL's start sequence fails: `device_open()` ignores the refused
`SET_MODE 2` (`device_set_mode()` logs the ioctl error), but its next bootloader exchange gets
-ENODEV (the chip is still off), so NFC cannot be switched on in Settings. The chip, the bus, the pins, the clock and the NCI path are still
checked by the self-test. Options:

1. Open G-NFC-FW: full 4.9 behaviour; the HAL reads the bootloader version and **updates the chip
   firmware if its image differs** (irreversible on the chip). Compare first: the self-test's
   CORE_INIT_RSP manufacturer info (chip firmware version) against the vendor image version.
2. A read-only bootloader gate: allow bootloader mode but forward only bootloader commands known
   to be read-only (version/info) and refuse erase/write commands. Needs the S3NRN82 bootloader
   command set (the HAL uses 0x02, 0x04, 0x05; 4.9's test used type 0 command 1 = info); not
   implemented.

### 2.5 Reading the chip firmware version on 4.9 (before deciding G-NFC-FW)

Everything here runs on the phone booted into the **4.9** system (stock or the 4.9-kernel ROM);
nothing enters bootloader mode under 6.12. On 4.9 the vendor HAL itself enters bootloader mode at
every NFC start (section 2.1), so one NFC toggle there is what that system does daily anyway.

1. Capture the HAL log of one NFC start:
   `adb logcat -b all -c; adb logcat -b all -v time > nfc49.txt` (keep it running), then
   Settings -> Connections -> NFC off and on once, then stop the capture.
2. `grep -iE "FW version|Image Version|Bootloader: Version|F/W Update|Updating mode|RF Version" nfc49.txt`.
   The HAL (`nfc_nci_sec.so`, format strings from the vendor image) prints:
   - `FW version (...): x.y.z`: the firmware running in the chip;
   - `Image Version: xx.xx.xx`: the version of `/vendor/firmware/nfc/sec_s3nrn82_firmware.bin`;
   - `Bootloader: Version ..`: the chip bootloader;
   - `Enter F/W Updating mode` / `F/W Update complete` only if it updated the chip right then
     (the chip then carries that image).
   A different HAL build may word these differently; then also `adb shell getprop | grep -i nfc`
   (the HAL sets `nfc.fw.rfreg_ver`, `nfc.fw.swreg_ver` and the `*_display_ver` properties).
3. Make sure the two systems ship the same image: `adb shell sha256sum
   /vendor/firmware/nfc/sec_s3nrn82_firmware.bin` on 4.9 against the 6.12 vendor image
   (`c62dae36bb5ea1db79d4e96ad3d0590aa2eba361784f0add03a14220fa2e0290`, header build date
   2018-11-12 07:23).
4. Decision aid: same image hash and the 4.9 log shows chip version = image version (or the 4.9
   HAL just updated it) -> with G-NFC-FW open the 6.12 HAL finds nothing to update (it still
   enters bootloader mode to read the versions). Different versions -> opening G-NFC-FW lets the
   HAL rewrite the chip firmware.
5. Optional, 4.9 kernel only: `adb shell cat /sys/class/nfc_test/test` prints `BL ver: ..`
   (4.9 `FEATURE_SEC_NFC_TEST`; it enters bootloader mode under 4.9 to read the bootloader
   version, the same step the 4.9 HAL performs). The 6.12 trial self-test (section 5) reads the
   CORE_INIT manufacturer information in normal mode only, for comparison.

## 3. NFC rail: VDD_NFC_1P8 = S2MPS18 LDO38

4.9 DT `LDO38 { regulator-name = "VDD_NFC_1P8"; 1800000 uV; regulator-initial-mode = <2>; }`
(no always-on). `regulator-initial-mode <2>` = `SEC_OPMODE_MIF` -> `s2mps18_of_map_mode()` 0x2 ->
enable bits 7:6 = 0b10 (on while PWREN_MIF). 4.9 `sec_nfc` enabled it at probe (`ldo_control`) and
never disabled it; the HRM sensor uses it as its I2C pull-up (`hrmsensor,i2c_1p8`). L38CTRL is
0x6F (4.9 `S2MPS18_PMIC_REG_L38CTRL`), vsel 0x2c = 1.8 V (0.7 V + 25 mV steps).

The driver reads 0x6F at probe (ACPM read):
- mode 0b10 or 0b11 at 1.8 V: on (bootloader); **NFC works with G-NFC-PWR closed**, nothing written;
- mode 0b00: off; with G-NFC-PWR closed the chip is unpowered, power-on is refused and logged;
- anything else: no write, state unknown (power-on still attempted, as 4.9 would).

**Gate G-NFC-PWR** (DT `samsung,nfc-rail-update` on the S2MPS18 node; absent). The sealed ACPM
policy (`acpm_mfd.h`/`acpm_mfd.c`) then passes exactly:

| Request | Register | Precondition (read first) | Value | Read-back |
|---|---|---|---|---|
| on | L38CTRL 0x6F, mask 0xc0 | vsel 0x2c and mode 0b00 | 0x80 (0x2c -> 0xac, the 4.9 value) | exact merge, else -EIO |

"On" requests: at most 4 per 60 s, then a backoff 10 s doubling to 5 min. The driver switches the
rail on only if it found it off. There is no "off" request (r1 S6): the rail is shared (HRM I2C
pull-up) and, as in 4.9, stays on once on until the PMIC is reset; NFC never switches it off.

## 4. eSE / SIM (documented only)

4.9 config: `CONFIG_ESE_P3_LSI=y`, `CONFIG_ESE_SECURE=y`, `ESE_SECURE_SPI_PORT=7`,
`ESE_SECURE_USI_MODE=12`. The embedded secure element is on `spi@108A0000` (`ese_spi@0`,
compatible `ese_p3`, 13 MHz, CS `ese_p3,cs-gpio`, rail `VDD_ESE_1P8`, pinctrl ese_active/suspend).
With ESE_SECURE the SPI port belongs to the secure world: `sec_nfc` probe and `ese_p3` suspend call
`exynos_smc(0x83000032)` (and resume `0x83000033`) to hand the port to/from the TEE; payments
(Samsung Pay) run in the TEE (Teegris) and reach the eSE there. The SIM (UICC) is reached over SWP
from the NFC controller itself; routing is NFC-controller configuration from the HAL
(`DEFAULT_ROUTE=0x03`, `DEFAULT_OFFHOST_ROUTE=0x02`), no kernel path. Depends on the TEE track
(Teegris driver, the SMC services above); nothing of it is ported or called in hw5.

## 5. Self-test (DT `samsung,nfc-selftest`, trial DTB only)

At probe, before `/dev/sec-nfc` exists (no race with the HAL): normal mode only (SET_MODE 1:
FIRM low before VEN), NCI `CORE_RESET_CMD` 20 00 01 00 (keep configuration) and `CORE_INIT_CMD`
20 01 00, notifications skipped, 500 ms per response, then off. Line:
`hw5 selftest: nfc PASS NCI version 0x.., CORE_INIT_RSP <bytes>` (manufacturer id and info = the
last 5 bytes) or `nfc FAIL <stage>` with the raw bytes, or `nfc FAIL unavailable` (pins unusable,
rail off or unknown). No firmware/bootloader mode.

## 6. Every write and its gate

| Target | Write | When | Gate |
|---|---|---|---|
| PCAL6524 OUT1 0x05 / CFG1 0x0d bit 3 (VEN) | level, output | probe (off), SET_MODE, NPT off, release/remove/shutdown | none (4.9 parity), owner-validated |
| PCAL6524 OUT1 / CFG1 bit 1 (FIRM) | level, output | probe (low), SET_MODE, SLEEP/WAKEUP, NPT off | none (4.9 parity), owner-validated; high-before-VEN-rise only via G-NFC-FW |
| PCAL6524 OUT0 / CFG0 bit 7 (BT_REG_ON) | as hw4 | rfkill, BT self-test | unchanged |
| SoC PERIC1 SYSREG 0x1081102c | SW_CONF = I2C | USI08 probe | SoC (USI driver) |
| SoC USI08 wrapper, HSI2C | controller setup | probe / transfers | SoC |
| SoC PMU CLKOUT1 (OSC_NFC) | enable/disable | CLK_REQ while powered | SoC (legacy CMU) |
| S2MPS18 L38CTRL 0x6F | 0b00 -> 0b10 only (never off) | probe if off | **G-NFC-PWR** (closed) |
| NFC chip | NCI CORE_RESET (keep config), CORE_INIT | trial self-test | DT opt-in |
| NFC chip | bootloader entry, NPT on | HAL request | **G-NFC-FW** (closed: refused) |

## 7. DT and config

- `exynos9810-crownlte-hw5-nfc.dtsi`: the owner on `gpio@22`, the USI08 sysreg/wrapper/HSI2C,
  `nfc@27`. Trial `exynos9810-crownlte-romram-v23a-hw5.dts` = hw4 trial + hw5-nfc + the self-test;
  daily `exynos9810-crownlte-hw5.dts` = hw4 daily + hw5-nfc (no self-test);
  `exynos9810-crownlte-romram-v23a-hw5-gates-open.dts` = trial + every hw3-hw5 gate (compile check
  only).
- `crownlte-hw5.config` = hw4 + `CROWNLTE_PCAL6524`, `CROWNLTE_SEC_NFC`.
- The hw5 kernel needs a hw5 DTB: with an older DTB (`nxp,pcal6524`, no owner) Bluetooth would
  wait for the owner.

## 8. Build

- W=1 0/0: `crownlte-pcal6524.c`, `crownlte-sec-nfc.c`, `samsung-bcm43xx-bt.c`, `acpm_mfd.c`,
  `s2mps18-acpm.c`.
- Full build from a clean O= (e39d45008 with the hw4 config): 73 warnings, all in the vendor
  `bcmdhd_101_16` Wi-Fi driver (pre-existing, as hw4). hw5 Image (incremental on that tree)
  0 warnings, sha256 f326a780 (r1: f326a780 -> 638aadbe); a second make compiles nothing.
  S2 guard pass. r1 changes no DT: all DTB hashes below are unchanged.
  `crownlte-hw5.config` is stable under olddefconfig.
- DTBs: trial `exynos9810-crownlte-romram-v23a-hw5` 588becb4, daily `exynos9810-crownlte-hw5`
  3a748676, gates-open check 0e191e4d (not packed): 33 dtc warnings each, as hw4. hw4
  (e1d7bddb / ed2c588e), hw3 (0f7d6c30 / bce6f8b4), hw2 (5e5cd3f4 / ac7ef6c2) and hw1
  (93157c30 / c68265a1) trial/daily rebuild byte-identical. Decompiled: `gpio@22` is
  `samsung,crownlte-pcal6524` without `gpio-controller`, pins 7/9/11; `nfc@27` has ven 11 /
  firm 9; the trial DTB adds `samsung,nfc-selftest`; neither has `samsung,g-nfc-fw-armed` nor
  `samsung,nfc-rail-update` (only gates-open has both).
- Pack `rom-ram/pack-romram-hw5-r1` (ramdisk build-37 unchanged), PC
  `trial-romram-20261104\hw5-r1\` (the hw5 image is withdrawn).

## 9. Owner test plan

1. `dmesg | grep -iE "pcal6524|P0_7|P1_|sec-nfc|nfc|VDD_NFC|bt selftest|hw5 selftest"`: the owner's
   probe dump and pin lines (P0_7 / P1_1 / P1_3 "at probe"), "claimed by BT_REG_ON (bcm43xx)",
   "claimed by NFC_VEN/NFC_FIRM (sec-nfc)", the rail line (on / off + gate), `/dev/sec-nfc: ...`,
   and on the trial DTB `hw5 selftest: nfc PASS ...` (or the FAIL stage).
2. Bluetooth regression: toggle BT in Settings several times, pair/connect a device; the owner
   logs a validated P0_7 write each time; no "UNSAFE".
3. `ls -l /dev/sec-nfc` (nfc nfc, 0660).
4. Settings -> NFC on, gate closed: expected to fail; dmesg "SET_MODE bootloader refused: gate
   G-NFC-FW closed", logcat of `vendor.sec_nfc_hal_service`. Nothing else changes; BT unaffected.
5. Owner decision for G-NFC-FW (section 2.4): compare the chip firmware version (self-test
   manufacturer info) with the vendor image first. With it open (owner-built trial DTB): NFC on in
   Settings, read an NDEF tag (e.g. a phone-written NTAG), Android Beam/HCE optional; payment is
   not expected (eSE/TEE).
6. If the rail line says off: decide G-NFC-PWR; after opening, dump 0x6F before/after (0x2c ->
   0xac).

## 10. r1 (Sol R1 on 2497bbe53)

S1 (the G-NFC-FW policy) is with the owner; nothing changed for it.

| # | Finding | Change |
|---|---|---|
| S2 | uncertain pins skipped the input-vs-output check | `crownlte-pcal6524.c` `exp_validate()`: the physical level of every allowlisted output pin is checked against the actual output latch, uncertain or not; a no-change request clears "uncertain" only after that validation |
| S3 | one probe write error disabled the pins for good | `crownlte-sec-nfc.c`: no cached "pins_ok"; every pin request goes to the owner (permanent: refused pin / unsafe; transient: retried, owner backoff) |
| S4 | power off discarded VEN/FIRM errors | `sec_nfc_power_off_locked()` returns the error and leaves `ven_unknown`; SET_MODE OFF (also when already OFF), NPT OFF (now returns the error), open, close, remove, shutdown retry it; probe starts unknown |
| S5 | poll ready only at READ_TIMES exactly | `>= SEC_NFC_READ_TIMES` |
| S6 | NFC removal could cut the shared rail | no off request in the ACPM policy, no off path in the driver; LDO38 stays on once on (4.9) |
| S7 | two opens possible while off | exclusive open reservation, released on close |
