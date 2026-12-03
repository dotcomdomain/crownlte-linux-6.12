# crownlte hardware stage hw5: NFC (G-NFC-BL, G-NFC-FW, G-NFC-PWR) and the PCAL6524 owner

Branch `crownlte-hw-5` from e39d45008 (hw4 r2, Sol-approved). Build only; nothing here has run on
the phone.

| # | Item | Result | Hardware writes | Gate |
|---|---|---|---|---|
| 1 | PCAL6524 expander: one owner, BT and NFC consumers | done | expander OUT/CFG bits of claimed pins only | - |
| 2 | NFC `/dev/sec-nfc` (4.9 ABI) on USI08 | done | expander VEN/FIRM; SoC USI08/HSI2C, CLKOUT1 | **G-NFC-BL** owner gate, closed (open only in the `-nfcbl` trial DTB); **G-NFC-FW** closed |
| 3 | NFC rail VDD_NFC_1P8 (S2MPS18 LDO38) | read; switch-on gated | none while closed | **G-NFC-PWR** closed |
| 4 | eSE / SIM | documented only | none | TEE track |
| 5 | self-test (DT opt-in, trial DTB) | done | NCI CORE_RESET/CORE_INIT in normal mode | - |

**Most important finding:** the vendor HAL enters bootloader mode on every start (section 2.1), so
with G-NFC-FW closed the vendor HAL cannot bring NFC up. r2 adds the gate **G-NFC-BL** (section
12), since r3 an **owner gate, closed** in the hw5 trial and daily DTBs (NFC then cannot be
switched on, as before) and open only in the separate `-nfcbl` trial DTB. Open, it allows
bootloader mode but forwards only the exact packet the same HAL sends at every NFC start on 4.9
(command 1, "get bootloader information"): 4.9-equivalent exposure. It blocks every update,
erase and write command the HAL knows (commands 2/4/5, data packets). It does not prove what
command 1 does inside the bootloader (its 7-byte parameter is undocumented). With it open and
the chip firmware equal to the vendor image NFC works with G-NFC-FW closed; when they differ the
HAL's update packets are refused and NFC stays off on 6.12 (section 12.4). G-NFC-FW (a firmware
rewrite) stays an owner decision (section 2.4); section 2.5 shows how to read the chip firmware
version on 4.9 first. r1 = Sol R1 S2-S7 (section 10).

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
r2/r3: with G-NFC-BL open (section 12; an owner gate, closed in the hw5 trial and daily DTBs)
`SET_MODE` 2 is allowed as a command-1-only session; `SET_NPT_MODE` ON still needs
G-NFC-FW. With G-NFC-FW open G-NFC-BL has no effect (no filter, no timeout).

### 2.4 Consequence and options (owner decision)

With G-NFC-FW closed the vendor HAL's start sequence fails: `device_open()` ignores the refused
`SET_MODE 2` (`device_set_mode()` logs the ioctl error), but its next bootloader exchange gets
-ENODEV (the chip is still off), so NFC cannot be switched on in Settings. The chip, the bus, the pins, the clock and the NCI path are still
checked by the self-test. Options:

1. Open G-NFC-FW: full 4.9 behaviour; the HAL reads the bootloader version and **updates the chip
   firmware if its image differs** (irreversible on the chip). Compare first: the self-test's
   CORE_INIT_RSP manufacturer info (chip firmware version) against the vendor image version.
2. A command-1-only bootloader gate: allow bootloader mode but forward only the version/info
   packet the HAL sends at every start and refuse every update/erase/write command. **Implemented
   as the owner gate G-NFC-BL (section 12): closed in the hw5 trial and daily DTBs, open in the
   `-nfcbl` trial DTB.**

### 2.5 Reading the chip firmware version on 4.9 (before deciding G-NFC-FW)

Everything here runs on the phone booted into the **4.9** system (stock or the 4.9-kernel ROM);
nothing enters bootloader mode under 6.12. On 4.9 the vendor HAL itself enters bootloader mode at
every NFC start (section 2.1), so one NFC toggle there is what that system does daily anyway.

1. Capture the HAL log of one NFC start:
   `adb logcat -b all -c; adb logcat -b all -v time > nfc49.txt` (keep it running), then
   Settings -> Connections -> NFC off and on once, then stop the capture.
2. `grep -iE "FW version|Image Version|Bootloader: Version|F/W Update|Updating mode|RF Version" nfc49.txt`.
   The HAL (`nfc_nci_sec.so`, format strings from the vendor image) prints (corrected in the
   firmware-comparison research, section 11.4, which has the full list):
   - `print_version: Chip version : ...`: the firmware running in the chip;
   - `get_image_version: FW version (<ptr>): 45.0.51` and `print_version: Image version: ...`:
     the version of `/vendor/firmware/nfc/sec_s3nrn82_firmware.bin` (not the chip);
   - `Bootloader: Version ..`: the chip bootloader;
   - `Need to update image`, `NFC need to update!!`, `HASH check...`, `F/W Update complete` only if
     it updated the chip right then (the chip then carries that image).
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
| PCAL6524 OUT1 / CFG1 bit 1 (FIRM) | level, output | probe (low), SET_MODE, SLEEP/WAKEUP, NPT off | none (4.9 parity), owner-validated; high-before-VEN-rise only via G-NFC-BL or G-NFC-FW (both closed) |
| PCAL6524 OUT0 / CFG0 bit 7 (BT_REG_ON) | as hw4 | rfkill, BT self-test | unchanged |
| SoC PERIC1 SYSREG 0x1081102c | SW_CONF = I2C | USI08 probe | SoC (USI driver) |
| SoC USI08 wrapper, HSI2C | controller setup | probe / transfers | SoC |
| SoC PMU CLKOUT1 (OSC_NFC) | enable/disable | CLK_REQ while powered | SoC (legacy CMU) |
| S2MPS18 L38CTRL 0x6F | 0b00 -> 0b10 only (never off) | probe if off | **G-NFC-PWR** (closed) |
| NFC chip | NCI CORE_RESET (keep config), CORE_INIT | trial self-test | DT opt-in |
| NFC chip | bootloader entry + one command 1 (get bootloader information; the packet the HAL sends at every 4.9 NFC start; its effect inside the bootloader is not known) per session | HAL request (every NFC start) | **G-NFC-BL** (owner gate: closed; open in the `-nfcbl` trial DTB) |
| NFC chip | any other bootloader packet (commands 2/4/5: update, sector write, complete; data), NPT on | HAL request | **G-NFC-FW** (closed: refused before the chip, chip forced to normal mode) |

## 7. DT and config

- `exynos9810-crownlte-hw5-nfc.dtsi`: the owner on `gpio@22`, the USI08 sysreg/wrapper/HSI2C,
  `nfc@27` (r3: without `samsung,g-nfc-bl-armed`). `exynos9810-crownlte-hw5-nfc-bl.dtsi` adds
  it (G-NFC-BL open); only `exynos9810-crownlte-romram-v23a-hw5-nfcbl.dts` (trial + the gate) and
  the gates-open check include it.
  Trial `exynos9810-crownlte-romram-v23a-hw5.dts` = hw4 trial + hw5-nfc + the self-test;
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
- r2 (R2-S4 + G-NFC-BL on in trial and daily; superseded by r3): W=1 0/0 on the five files
  above; Image 0 warnings, sha256 09200aea, a
  second make compiles nothing; S2 guard pass; `crownlte-hw5.config` unchanged and stable. DTBs:
  trial 834d4988, daily 8519683b, gates-open check 8b2261d4 (33 dtc warnings each); the only
  differences to r1 are `samsung,g-nfc-bl-armed` on `nfc@27` and the model strings. hw1-hw4
  DTBs byte-identical (hashes above). Host test `tools/testing/crownlte/sec-nfc-bl-test.sh`:
  52334915 checks, 0 failures (section 12.5). Pack `rom-ram/pack-romram-hw5-r2`, PC
  `trial-romram-20261104\hw5-r2\` (replaces hw5-r1).
- r3 (Sol R3): W=1 0/0 on the five files; Image 0 warnings, sha256 091b1ea5, a second make compiles
  nothing; S2 guard pass; config unchanged. DTBs: trial 588becb4 and daily 3a748676, both
  byte-identical to r1 (588becb4 / 3a748676: G-NFC-BL closed, r1 model strings); `-nfcbl` trial
  b1684698 (= trial + `samsung,g-nfc-bl-armed` + its model string); gates-open check
  8da83fb5; 33 dtc
  warnings each. hw1-hw4 byte-identical. Host test 52534927 checks, 0 failures. Packs
  `rom-ram/pack-romram-hw5-r3` (trial DTB, G-NFC-BL closed) and `rom-ram/pack-romram-hw5-r3-nfcbl`
  (G-NFC-BL open); PC `trial-romram-20261104\hw5-r3\` and `\hw5-r3-nfcbl\` (replace hw5-r2).
- r4 (Sol R4 nit): W=1 0/0, Image 0 warnings, sha256 10b0ad38, a second make compiles nothing;
  guard pass; every DTB unchanged from r3. Host test 52534941 checks, 0 failures. Packs
  `pack-romram-hw5-r4` / `pack-romram-hw5-r4-nfcbl`, PC `hw5-r4\` / `hw5-r4-nfcbl\` (replace r3).

## 9. Owner test plan

1. `dmesg | grep -iE "pcal6524|P0_7|P1_|sec-nfc|nfc|VDD_NFC|bt selftest|hw5 selftest"`: the owner's
   probe dump and pin lines (P0_7 / P1_1 / P1_3 "at probe"), "claimed by BT_REG_ON (bcm43xx)",
   "claimed by NFC_VEN/NFC_FIRM (sec-nfc)", the rail line (on / off + gate), `/dev/sec-nfc: ...`,
   and on the trial DTB `hw5 selftest: nfc PASS ...` (or the FAIL stage).
2. Bluetooth regression: toggle BT in Settings several times, pair/connect a device; the owner
   logs a validated P0_7 write each time; no "UNSAFE".
3. `ls -l /dev/sec-nfc` (nfc nfc, 0660).
4. Settings -> NFC on with the trial or daily DTB (G-NFC-BL closed): expected to fail, dmesg
   "SET_MODE bootloader refused: gates G-NFC-FW and G-NFC-BL closed"; nothing else changes. With
   the `-nfcbl` trial DTB (only after the owner opens G-NFC-BL): section 12.6.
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

r2 (Sol R2, approved at 81fd94c2e with one nit): **R2-S4** `crownlte-sec-nfc.c`: FIRM writes are
tracked like VEN (`firm_unknown`, set by any failed FIRM write, cleared by a validated one); the
same-mode shortcut for OFF is bypassed while VEN off or FIRM low is unconfirmed
(`sec_nfc_off_unconfirmed()`), so SET_MODE OFF, open, close, remove and shutdown retry an
incomplete power off; probe starts with both unknown.

r3 (Sol R3 on f142f78c3; R2-S4 resolved):

| # | Finding | Change |
|---|---|---|
| R1-S1 | "no firmware-storage write" for G-NFC-BL unproven (command 1's internal effect unknown) | section 12 states the precise guarantee (4.9-equivalent exposure, every known update/erase/write command blocked, command 1 not proven); G-NFC-BL is an owner gate: closed in the trial and daily DTBs (both byte-identical to r1 again), open only in the new `-nfcbl` trial DTB (`exynos9810-crownlte-hw5-nfc-bl.dtsi`) |
| R3-S1 | 3 tries counted sends, not bus attempts (adapter retries 3: up to 12) | command 1 is sent with the adapter retries off for that transfer (`sec_nfc_send_once()`): 3 sends = at most 3 attempts; doc: a failed attempt may still have delivered the packet |
| R3-S2 | expiry best effort; a write stalled in its copy could forward command 1 after the deadline | the filter checks the deadline after the copy, right before the transfer (`SEC_NFC_BL_REFUSE_EXPIRED`); doc: the forced power cycle at the deadline is subject to scheduling and the mutex; host test cases added |

r4 (Sol R4 APPROVED at 78bf2b82d, one nit): **R3-S2** the deadline check ran before `read_mutex`
and the bus lock; a thread delayed there could still send command 1 after expiry. Now
`sec_nfc_send_once()` rechecks it with both locks held, immediately before `__i2c_transfer()`;
a late send releases both and is refused like an expired write (`sec_nfc_bl_send_expired()`,
host test cases); the remaining preemption/interrupt window is stated in 12.3.

## 11. Can the chip firmware be compared with the vendor file byte for byte?

Owner question before deciding G-NFC-FW. Answer: **no byte-for-byte or checksum readout is
possible with any known bootloader command**, but it is provable that the vendor HAL **will not
write** the chip when two facts hold (11.3), and both can be checked without bootloader mode on
6.12. Evidence below is from `nfc_nci_sec.so` (sha256 14c19ad4...; disassembled with
llvm-objdump-18, string references resolved), offsets are in that file.

### 11.1 How the HAL decides to write firmware

**Image file** (`nfc_hal_get_update_image`, 0x11a20: `fopen`/`fread` of the whole file at
0x12020-0x12080, name built from the chip code `sec_s3nrn` + product, an `_k<key>` variant tried
first, else `FW_FILE_NAME`). Header fields read by `nfc_fw_get_image` (0xfed0) and
`get_image_version` (0x12560); values of the vendor file (sha256 c62dae36...):

| Offset | Field | Vendor file |
|---|---|---|
| 0x00-0x0b | build date (ASCII) | `201811120723` |
| 0x10, 0x11, 0x12 | **firmware version** (3 bytes; u32 at 0x10 copied to `info[0..3]`) | 0x45, 0x00, 0x51 (`45.0.51`) |
| 0x14 / 0x18 | offset / size of a 128-byte block, used when the bootloader key byte is 0 | 0x2c / 0x80 |
| 0x24 / 0x28 | the same for key byte != 0 | 0xac / 0x80 |
| 0x1c / 0x20 | payload offset / payload sectors | 0x12c / 37 |

The payload is 37 x sector size (from the bootloader info): 0x12c + 37 x 4096 = 151852 = the file
size, so the payload runs to the end of the file. `nfc_fw_get_image` hashes it with SHA-1
(bootloader version byte <= 0x73) or SHA-256 (>= 0x74) (0xffc8-0x10084); the 128-byte block is the
signature (two keys). There is no CRC or hash of the *chip* anywhere in this path.

**Chip version** (normal mode, NCI): `nfc_hal_postinit_sm` takes the packet with `len = pkt[4]`,
payload at `pkt+5`, and passes the first 3 of the **last 4 payload bytes** to
`select_image_set_fw_version(.., 3)` (0x13c88-0x13cd8 for NCI 1.0 = CORE_INIT_RSP, whose last
4 bytes are the manufacturer-specific information; 0x13974-0x139ac the same rule on another packet
for NCI 2.0).

**Decision** (`nfc_hal_postinit_sm` 0x13d40 -> `nfc_fw_get_image` -> `nfc_hal_get_update_image`
type 1 -> `check_update`, 0x127e8-0x12980), with `FW_UPDATE_MODE` from
`libnfc-sec-vendor.conf` (vendor value **0**):
- mode 0: compare chip and image version byte by byte; **any difference** (also a downgrade) ->
  "Need to update image" -> `NFC need to update!!` (0x13d68) -> `device_set_mode(2)` (0x13d8c) ->
  `nfc_hal_fw_sm`; all equal -> the image is freed, NULL returned, no bootloader write. For the
  firmware type the middle byte is masked out (`csel w10, wzr, w8, eq` at 0x12930): bytes 0 and 2
  decide;
- mode 1: update only if the image is newer; mode >= 2: always ("Force update by config option!");
- independently, property `nfc.fw.downloadmode_force` = 1 (`check_force_fw_update_mode`, 0x12d70)
  forces an update at open ("NFC need to update FW!(force update)", 0x1338c -> `fw_force_update`).
(`nfc_fw_force_update_check`, 0x10110, with the same three modes, has no caller in this build.)

So the decision is **versions only**, no hash comparison with the chip.

### 11.2 The bootloader protocol the HAL uses

Packets (`__send_to_bootloader`, 0xfc90): byte 0 = type (0 command, 1 data) | a 0x80 toggle that
alternates per packet, byte 1 = command, bytes 2-3 = payload length (LE, <= 256), payload.

| Command | Where | Meaning (from the HAL's own log lines) |
|---|---|---|
| 1, 7-byte parameter (`get_bootparam_for_coldreset()` buffer) | `nfc_hal_open_sm` 0x12f88-0x12fa8, every open | "Get Bootloader information." -> reply: version 4 bytes, sector size, page size, product (0x13044-0x130f4) |
| 2, 4-byte parameter | `nfc_hal_fw_sm` 0x142e4 | enter update; followed by data packets "HASH check..." (hash of the payload, 0x14214) and "HASH checking is succeed, signature check..." (the 128-byte signature, 0x14350) |
| 4, 4-byte parameter + 256-byte data frames | 0x14624, 0x146a8 | "sector update" |
| 5 | 0x14308 | complete -> "F/W Update complete" (0x14258) |

4.9 `sec_nfc.c` knows only command 1 (its test sends `00 01 00 00`). **No read-back, flash-read
or checksum command is used by the HAL or 4.9**; commands 0, 3 and > 5 are unknown and must not be
probed (one may erase). The only hash check happens **inside an update session** (after command 2)
and checks the data the HAL is about to write, so it cannot serve as a read-only comparison.
**Conclusion: a byte-for-byte (or checksum) comparison of the flashed image is not possible.**

### 11.3 What is provable instead

(a) **The file is the one 4.9 has been using.** The phone's vendor partition (PC
`tools\backup-20261103\VENDOR.img`, sha256 29df5d2b..., ext4, extracted read-only with `debugfs`)
and the 6.12 ROM's vendor tree have byte-identical files:

| File | sha256 (both) |
|---|---|
| `/vendor/firmware/nfc/sec_s3nrn82_firmware.bin` | c62dae36bb5ea1db79d4e96ad3d0590aa2eba361784f0add03a14220fa2e0290 |
| `/vendor/lib64/nfc_nci_sec.so` | 14c19ad4de0207dc64cbeed852f88ed6b738391aef4561bf7e8d5fca56845fb5 |
| `/vendor/etc/libnfc-sec-vendor.conf` | 3b6f1e024b8ae28d347fb24d45d083eacd3cae774b1f852fcd3ae752baf0ce74 |

The same HAL with the same image and config runs on 4.9 at every NFC start, so on 4.9 it already
compares (and, if they ever differed, wrote) exactly this image.

(b) **The chip version equals the image version, read in normal mode.** The image version is
file bytes 0x10/0x11/0x12 = 0x45/0x00/0x51. The chip version is the first three of the last four
payload bytes of CORE_INIT_RSP (NCI 1.0). The hw5 trial self-test (section 5) sends CORE_RESET
and CORE_INIT in normal mode and logs the whole CORE_INIT_RSP: if it reports NCI version 0x10,
the last 4 bytes of that RSP are `<v0> <v1> <v2> <x>` and the HAL will not write when `v0 == 0x45`
and `v2 == 0x51` (`v1` is not compared; for safety require `v1 == 0x00` too). If the self-test
reports NCI version 0x20, the HAL reads the version from another packet that the self-test skips;
use the 4.9 log (11.4) instead.

With (a) and (b), `FW_UPDATE_MODE=0` and `nfc.fw.downloadmode_force` unset, the HAL's only
bootloader use on 6.12 is command 1 (bootloader information) at open, as on 4.9 every day.

### 11.4 4.9-side evidence (adb, phone booted into 4.9; nothing on 6.12)

```
adb shell getprop nfc.fw.downloadmode_force          # expect empty or 0
adb shell sha256sum /vendor/firmware/nfc/sec_s3nrn82_firmware.bin /vendor/lib64/nfc_nci_sec.so
                                                    # expect c62dae36... and 14c19ad4...
adb logcat -b all -c
adb logcat -b all -v threadtime > nfc49.txt          # keep running; in Settings: NFC off, then on; Ctrl-C
grep -E "SecHAL" nfc49.txt | grep -E "Get Bootloader information|Bootloader: Version|bl->product|force_update_mode|FW version \(|Chip version|Image version|Update mode is|Need to update image|NFC need to update|Try to F/W update|HASH check|sector is selected|sector update|F/W Update complete|Failed to get bootloader"
```

Log tag `SecHAL`, lines (format strings from the HAL):

| Line | Meaning |
|---|---|
| `nfc_hal_open_sm: Get Bootloader information.` / `Bootloader: Version %02x.%02x.%02x.%02x(N%d), Sector size: %d, Page size: %d` | command 1 at open (normal) |
| `check_force_fw_update_mode: force_update_mode : %d` | must be 0 |
| `get_image_version: FW version (%p): %x.%x.%x` | the **image** version, expect `45.0.51` |
| `print_version: Chip version : 0x..` and `print_version: Image version: 0x..` | chip vs image, the FW lines expect equal |
| `check_update: Update mode is %d` | expect 0 |
| `nfc_hal_get_update_image: Need to update image`, `nfc_hal_postinit_sm: NFC need to update!!`, `nfc_hal_open_sm: NFC need to update FW!(force update)`, `fw_force_update: Try to F/W update!` | an update is starting |
| `nfc_hal_fw_sm: HASH check...`, `HASH checking is succeed, signature check...`, `%d sector is selected`, `sector update`, `F/W Update complete` | an update ran |

The logcat buffer starts at boot, so it shows whether an update runs now, not whether one ever ran;
"chip version == image version and no update lines" is the evidence that matters. If an update
does run on 4.9 during the capture, toggle NFC once more: the second start must show equal
versions and no update lines.

### 11.5 Option: a command-1-only bootloader gate (design; implemented as owner gate G-NFC-BL, section 12)

The vendor HAL needs bootloader mode at every open only for command 1. A gate G-NFC-BL (separate
from G-NFC-FW) could allow bootloader mode while the kernel forwards, in that mode, only writes
that are exactly one type-0 command-1 packet (`(buf[0] & 0x7f) == 0x00`, `buf[1] == 0x01`,
length field == `count - 4` <= 7) and refuses every other write (data packets, commands 2/4/5 and
anything unknown) with -EPERM, logged; reads stay allowed. Effect: with equal versions the HAL
opens and NFC works with G-NFC-FW still closed; with different versions the HAL's command 2 is
refused before any erase or write (NFC then fails to start and the log shows
`NFC need to update!!`). It does not add a byte comparison; it makes the version check of 11.3
enforceable by the kernel. Unknown: the meaning of command 1's 7-byte parameter
(`get_bootparam_for_coldreset()`); it is what the HAL already sends on 4.9 at every NFC start.
r2 implements a stricter form: exactly 11 bytes, length field exactly 7, the parameter exactly
seven zero bytes (it is a .bss buffer the HAL never writes), once per session (section 12).

### 11.6 Safest decision procedure

1. On 4.9: `getprop nfc.fw.downloadmode_force` empty or 0; the two sha256 values of 11.4 match
   11.3 (a).
2. On 4.9: the logcat capture of 11.4 shows FW `Chip version` = `Image version` (45.0.51) and no
   update lines (or, after one update on 4.9, a second start with equal versions and none).
3. On 6.12 (hw5-r1 trial DTB, gates closed, no bootloader mode): `hw5 selftest: nfc PASS NCI
   version 0x10, CORE_INIT_RSP ...` whose last 4 bytes start `45 00 51`.
4. G-NFC-BL (section 12) is an owner gate. If the owner opens it (the `-nfcbl` trial), test NFC
   on 6.12 with G-NFC-FW still closed (section 12.6: Settings -> NFC on, tag read); a refused
   bootloader write in dmesg means the HAL wanted to update and its update packets were not sent.
5. Open G-NFC-FW only if a firmware update is actually wanted (versions differ and the owner
   accepts rewriting the chip with the 4.9 vendor image).

## 12. Owner gate G-NFC-BL: command-1-only bootloader session (r2, r3)

DT `samsung,g-nfc-bl-armed` on `nfc@27`, added by `exynos9810-crownlte-hw5-nfc-bl.dtsi`. r3 (Sol
R3 R1-S1): an **owner gate, closed** in the hw5 trial and daily DTBs; open only in the separate
trial DTB `exynos9810-crownlte-romram-v23a-hw5-nfcbl` (pack hw5-r4-nfcbl), for when the owner
opens it. G-NFC-FW is a separate gate and stays closed; with G-NFC-FW open G-NFC-BL has no effect
(4.9 behaviour: no filter, no timeout).

What it guarantees, and what not:

- Open, it forwards to the bootloader only the exact packet the same vendor HAL sends at every
  NFC start on 4.9 (command 1 with seven zero bytes): the exposure is 4.9-equivalent, not more.
- It blocks, before the chip, every update, erase and write command the HAL knows (commands 2,
  4, 5 and all data packets) and every other packet.
- It does **not** prove what command 1 does inside the bootloader. The HAL disassembly gives the
  packet's bytes and the reply it expects, not the bootloader's side effects; the parameter
  (`get_bootparam_for_coldreset()`, possibly a cold-reset boot parameter) is undocumented
  (11.5), so "no firmware-storage change" and "no erase in progress" are not proven for command
  1 itself. This is an assurance gap, not evidence that command 1 changes anything; it is the
  reason the gate is the owner's.
Code: `drivers/misc/crownlte-sec-nfc-bl.h` (the filter, pure code shared with the host test) and
`crownlte-sec-nfc.c` (session, refusal, timeout).

### 12.1 What it allows

- `SET_MODE` 2: VEN off, FIRM low, FIRM high, 20 ms, VEN on (the 4.9 bootloader entry). This
  starts a session.
- In a session: exactly **one** command 1 "get bootloader information" is forwarded (repeated
  only after a failed send, 12.2), and reads (its response; a read sends nothing to the chip).

### 12.2 Packet grammar

The HAL's `__send_to_bootloader()` (0xfc90) builds header and parameter in one buffer and sends
it with one `device_write()` (0xfd88), so one `write()` is one packet:

| Byte | Meaning | Forwarded only if |
|---|---|---|
| 0 | type (0 command, 1 data) \| 0x80 toggle | `0x00` or `0x80` (the HAL flips the toggle per packet and keeps it across sessions, so either value) |
| 1 | command (1 info, 2 enter update, 4 sector update, 5 complete) | `0x01` |
| 2-3 | parameter length, little endian | `07 00` |
| 4-10 | parameter | all zero: `get_bootparam_for_coldreset()` returns a 7-byte .bss buffer (0x1e280) that only the getter (0x12e40) and the open state machine (0x12f88) reference; nothing writes it |
| count | the write size | exactly 11 |

Refused before the I2C transfer, with the reason logged: every other length (a split or
fragmented command 1, two packets in one write, command 2's 8-byte packet, 256-byte data frames,
oversized writes, an unreadable buffer), a type other than command (data `0x01`/`0x81` and every
other byte-0 value), commands 0, 2-0xff, a length field other than 7, a non-zero parameter, and a
second command 1, and anything after the session deadline (12.3). A command 1 whose send failed
may be sent again: at most 3 sends per session (the HAL's `device_write()` makes up to 3 attempts
when its retry flag is set, 12.3). r3 (R3-S1): each send is exactly one bus transfer attempt. The
I2C core repeats a transfer that lost arbitration (-EAGAIN) up to `adapter->retries` times (3 on
this HSI2C, so r2 allowed up to 12 attempts); for command 1 the driver locks the bus, sets the
adapter's retries to 0 for that one `__i2c_transfer()` and restores them before unlocking
(`sec_nfc_send_once()`; every adapter user reads `retries` under that lock). A failed attempt
does not prove that nothing reached the chip: it may have delivered part or all of the packet,
so the bootloader may see up to 3 copies of the identical command-1 packet per session, never
any other bytes.

### 12.3 Refusal, latch, session end, errno

- Refusal: `G-NFC-BL: bootloader write of N bytes refused (<reason>), header xx xx xx xx: not
  sent to the chip; forcing normal mode (G-NFC-FW closed)`. The driver then switches to normal
  mode (`sec_nfc_set_mode(1)`: VEN off, FIRM low, 20 ms, VEN on): the chip reboots its NCI
  firmware. The bootloader saw only command 1 or nothing, so no update is half-done. If that
  switch fails the chip is switched off (power-off path, retried as r1 S4).
- Latch: after a refusal every write returns -EPERM (`write of N bytes refused: bootloader session
  refused or timed out`, ratelimited, no chip action) until the next `SET_MODE`, open or close,
  so the HAL's retries and the rest of a split packet never reach the NCI firmware either.
- Session end: `SET_MODE` 0 or 1 (also NPT OFF, close, remove, shutdown), a refusal, or the
  deadline 3 s after entry. `SET_MODE` 2 inside a session continues it (no second command 1).
- Deadline (r3, R3-S2; r4): every write in a session is judged after its buffer was copied (the
  copy may sleep on a user fault while holding the device mutex); past the deadline it is refused
  (`session deadline passed`), latched, and the chip forced to normal mode. r4 (Sol R4): the
  command 1 that passed that check is checked again in `sec_nfc_send_once()` with `read_mutex`
  and the bus lock held, immediately before `__i2c_transfer()`; past the deadline nothing is
  sent, both locks are released and the write is refused the same way (forced normal mode,
  latch). The remaining limit, precisely: between that last check and the controller starting
  the transfer the thread does not sleep and takes no mutex, but the window still includes
  spinlock contention (the clock enable lock in `clk_enable()`, the HSI2C driver lock before
  MASTER_RUN), execution time, preemption and interrupts, so a transfer can start after the
  deadline by that much, never after a mutex wait, a sleep or a user fault. The forced normal mode at the deadline
  itself runs from a delayed work item (`G-NFC-BL: bootloader session timed out after 3000 ms
  (command 1 done|not sent): forced to normal mode`, latched like a refusal); it is subject to
  scheduling and to acquiring the device mutex, so the power cycle can come later than 3 s (for
  example while a write is stalled in its copy), but that write is then refused by the check.
  Suspend is refused in bootloader mode (4.9), so for about that long.
- errno: **-EPERM**. The HAL does not branch on errno: `device_write()` (0xd850) logs `write
  error ret = -1, errno = 1, retry = 1` and returns the failure at once, or, only when a HAL
  config flag (hal+0x299 bit 6) is set, retries up to 3 writes (5 ms apart, a SLEEP/WAKEUP ioctl
  pair before one of them), which the latch refuses. Every errno ends the same way; EPERM makes
  the HAL log self-explaining. A faked success would only make the HAL wait for a reply.
- `SEC_NFC_DEBUG` prints the session state (`G-NFC-BL session/latched/info`).

### 12.4 What the HAL does, and what the owner sees

From the disassembly of `nfc_nci_sec.so` (sha256 14c19ad4..., identical in the 4.9 backup and the
6.12 ROM); offsets in that file.

**Versions equal** (chip firmware = image 45.00.51; the expected case after 11.6 steps 1-3):

1. open (the driver powers the chip off), SET_MODE 2 in `device_open()` (0xd488); the open state
   machine sets mode 2 again (0x12f38: same mode, the session continues), logs `Get Bootloader
   information.` and sends command 1 (0x12f88): forwarded; the reply gives the bootloader
   version, sector and page size. Should more than 3 s pass between `device_open()` and the open
   state machine, the session times out (normal mode, latched) and the SET_MODE 2 at 0x12f38
   starts a fresh one, so command 1 still goes through.
2. SET_MODE 1 (the session ends), NCI start; post-init reads the chip version from CORE_INIT_RSP
   and `check_update` finds no difference: no update. NFC turns on and works.
3. dmesg per NFC start: `NFC mode is : 2 (G-NFC-BL: command 1 only, 3000 ms)`,
   `G-NFC-BL: command 1 (get bootloader information) forwarded: 11`, `NFC mode is : 1`; no
   "refused" line.

**Versions differ, or `nfc.fw.downloadmode_force` = 1:**

1. As above, then `NFC need to update!!` (0x13d68) and SET_MODE 2 (0x13d8c): a new session.
   With the property set, `check_force_fw_update_mode()` (0x12d70) makes the HAL update at open
   (0x1338c -> `fw_force_update` 0x10310) without comparing versions.
2. `nfc_hal_fw_sm` sends command 2 "enter update" (4-byte parameter, an 8-byte packet `00|80 02
   04 00 ...`, 0x142e4): refused (length), never reaches the chip; the chip is forced to normal
   mode and keeps its old firmware, unchanged. A forced update is refused the same way: its first
   packet other than command 1 is command 2 as well, so the property cannot get an update packet
   to the chip either.
3. The HAL ignores that send's result (0x142e8 moves to the next state) and waits for a
   bootloader reply that never comes; its 5 s timer (`nfc_hal_fw_timeout`, 0x14b20) logs `FW
   Update fail!!`, sets the update state to 3 (failed) and reports status 0x03. Neither the
   timeout nor the error path (0x13efc) falls back to normal-mode NCI, so **NFC does not come up
   on 6.12 while the versions differ**; the NFC service is expected to close the HAL then
   (close: power off). Every NFC-on
   repeats this and is refused again. The chip keeps working on its old firmware where nothing
   forces the update (4.9 with matching versions; 6.12 only after an owner decision on G-NFC-FW).
4. What the owner sees: the NFC switch in Settings is expected to turn back off after a few
   seconds (the HAL's 5 s timer plus the service's own); dmesg
   `G-NFC-BL: bootloader write of 8 bytes refused (length not 11 (fragment, data or other
   command)), header 00 02 04 00` (or `80 02 04 00`); logcat (SecHAL) `NFC need to update!!`,
   `write error ret = -1, errno = 1`, `Failed to send header`, `FW Update fail!!`,
   `nfc_hal_fw_send_fw_status, status: 0x03`. None of the HAL's update, erase or write packets
   reached the chip.

The disassembly shows no other route to the bootloader: every bootloader packet goes through
`__send_to_bootloader()`, and the only one G-NFC-BL forwards is command 1 (whose internal effect
is not known, section 12 above).

### 12.5 Tests

- Host test `tools/testing/crownlte/sec-nfc-bl-test.sh` (run from the kernel tree; gcc, ASan +
  UBSan, `-Wall -Wextra -Werror`) compiles `crownlte-sec-nfc-bl.h` unchanged: **52534941 checks,
  0 failures** (r3: 52534927, r2: 52334915). Covered: all 256 x 256 x 256 values of bytes 0-2 with byte 3 in
  {00, 01, ff};
  every non-zero value of every parameter byte; every length 0..600 except 11 with a NULL packet
  pointer (the filter never reads a packet of the wrong length); 2 million random packets against
  an independent oracle; all 256 byte-0 values (only 0x00 and 0x80 pass: toggle-bit variants of
  command, data 0x01/0x81 and the rest refused); the HAL's streams (equal versions with either
  toggle; update: command 1, normal mode, bootloader again, command 2 refused, the HAL's three
  retries and the data frames latched; `downloadmode_force`: command 2 first); commands 0, 2-6,
  0x7f, 0x81, 0xff at 11 and 260 bytes; a data packet shaped like command 1; every length-field
  value; command 1 split at every point 1..10 (first fragment refused, second latched) and
  shifted; command 1 + command 2 in one write; an oversized/unreadable write; a second command 1;
  three failed transfers then a fourth refused; timeout latch and its clearing by a mode request.
  r3 (R3-S2): past the deadline command 1 (first, repeated after a failed send, or second),
  command 2 and an unreadable write are refused with "deadline passed" and latch; latched plus
  expired stays latched; a mode request clears it and a new session forwards again; outside a
  session the deadline has no effect; 200000 random packets past the deadline, none forwarded.
  r4: a command 1 judged in time whose deadline passes before the transfer (first, or a repeat
  after a failed send) ends refused and latched, not counted as sent; a mode request clears it.
- Mutation check: eight deliberate weakenings of the header (toggle mask, second-command check,
  latch on refusal, parameter check, length high byte, transfer limit, latch check, r3 deadline
  check) each make the test fail (1 to 435767 failures); r4: dropping the latch of a send that
  turned late fails 6 checks.
- The driver glue (session start/end, refusal, forced normal mode, timeout work, the one-attempt
  send) is W=1 clean and is checked on the phone by 12.6.

### 12.6 Owner test procedure

Only after the owner decides to open G-NFC-BL (12, what it does not prove). Steps 1-3 need no
gate; step 4 needs the `hw5-r4-nfcbl` pack.

1. On 4.9 (section 11.6 step 1): `getprop nfc.fw.downloadmode_force` empty or 0; the firmware and
   HAL sha256 values of 11.4 match 11.3 (a).
2. On 4.9 (11.6 step 2): the logcat of one NFC start shows chip version = image version (45.0.51)
   and no update lines (after an update on 4.9: a second start with equal versions and none).
3. On 6.12, hw5-r4 trial (G-NFC-BL closed): `hw5 selftest: nfc PASS NCI version 0x10,
   CORE_INIT_RSP ...` whose last 4 bytes start `45 00 51` (11.6 step 3).
4. NFC on with G-NFC-BL: boot the hw5-r4-nfcbl trial; the probe line reads `/dev/sec-nfc: ...
   gate G-NFC-FW closed, G-NFC-BL on (bootloader mode: command 1 only), G-NFC-PWR ...`. Then
   `adb logcat -b all -c; adb logcat -b all -v time > nfc612.txt` and, in a second shell, `adb shell su -c 'dmesg -w' | grep -iE "nfc|G-NFC"`; Settings -> Connections ->
   NFC on.
   - Expected with steps 1-3 passed: the three dmesg lines of 12.4 (versions equal), no
     "refused" line; NFC stays on; read an NDEF tag (e.g. a phone-written NTAG). Toggle NFC off
     and on three times: the same each time, a new session each time.
   - `bootloader write of 8 bytes refused ... header 00 02 04 00` (or `80 02 04 00`): the HAL
     wanted to update the chip; its update packets were not sent; NFC stays off on 6.12. Stop
     and report (dmesg + nfc612.txt); the G-NFC-FW decision is then the owner's (2.4, 11.6 step 5).
   - `session timed out` or `session deadline passed`: the HAL did not complete its command 1
     exchange in 3 s; report with the logcat.
5. Bluetooth regression (shared expander), as section 9 step 2; screen off/on with NFC on.
