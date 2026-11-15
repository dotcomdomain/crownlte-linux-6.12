# crownlte hardware stage hw7: NFC normal-mode wake (self-test FAIL CORE_RESET -6)

Branch `crownlte-hw-7` from `crownlte-int13-fix` c03158a65 (int13-fix r1, Sol-approved: int13 + the NFC
pin-bank fix, gpp5 on pinctrl@10830000, so the USI08 bus probes). NFC files only: `drivers/misc/crownlte-sec-nfc.c`, the new
`drivers/misc/crownlte-sec-nfc-seq.h`, `tools/testing/crownlte/sec-nfc-seq-test.{c,sh}`, this doc.
The hw7 pack PASSED on the phone (section 8); r1 = Sol R1-S1 (section 8). No DT change; no new pin, rail, PMIC or clock write.

## 1. The failure (trial i13fix, serial kmsg)

```
0.7434 sec-nfc 6-0027: VDD_NFC_1P8 (LDO38 0x6f=0xac) already on: no PMIC write
0.8314 NFC mode is : 1
0.8315 exynos5-hsi2c 108e0000.i2c: 9810 timing: ...   (controller reset after the failed transfer)
0.8561 NFC mode is : 0
0.8561 hw5 selftest: nfc FAIL CORE_RESET: -6
```

The CORE_RESET write was NACKed at the address (-ENXIO) right after the VEN rise, in normal mode.

## 2. Root cause: the chip sleeps until its wake pin (FIRM) is high

4.9 evidence (crownlte-hid-kernel `drivers/nfc/sec_nfc.c`, the vendor HAL `nfc_nci_sec.so` sha256
14c19ad4..., disassembly offsets):

- `sec_nfc_parse_dt()`: `pdata->wake = pdata->firm`. FIRM selects the boot (high at the VEN rise =
  bootloader) and, once booted in normal mode, is the chip's **wake pin**: `SEC_NFC_WAKEUP` sets it
  high, `SEC_NFC_SLEEP` low (`sec_nfc_ioctl()`, outside bootloader mode).
- `sec_nfc_set_mode(1)`: VEN off, FIRM low, 20 ms, VEN on, clock request armed, IRQ wake, 10 ms. FIRM
  stays **low**: the chip boots in normal mode and is asleep.
- HAL `device_set_mode()` (0xd5f4-0xd654): after `SET_MODE 1` it sets its "asleep" flag (byte at GOT
  0x1c570 = 1). (For a SEN6 chip, `hal+0x90 >= 0x90`, it also waits 100 ms "for firmware boot".)
- HAL `__send_to_device()` (0x12cf0) calls `device_wakeup()` (0xd740) before **every** NCI write: if
  asleep, ioctl `SEC_NFC_WAKEUP` (0x40045303), clear the flag, `OSI_delay(WAKEUP_DELAY)` ("Wakeup! in
  %d ms"; `WAKEUP_DELAY: 20` in the phone's HAL config, 10 if unset, 0xd4b4-0xd4dc), then write.
- `hal_update_sleep_timer()`: after `SLEEP_TIMEOUT` (1000 ms) idle, `device_sleep()` (0xd6c0):
  ioctl `SEC_NFC_SLEEP`.
- On the phone: 4.9 `nfc_state_print` "en: 0, firm: 0 ... mode 1, clk_state: 0" (asleep after the
  timeout); the chip answers `40 00 03 00 10 01` and CORE_INIT_RSP ending `45 00 51 02`.

The hw5 self-test sent CORE_RESET 10 ms after the VEN rise with FIRM low: the HAL never does that,
and the sleeping chip NACKs its address. The other candidates do not differ:

| Item | 4.9 | 6.12 (hw5/int13-fix) | Verdict |
|---|---|---|---|
| VEN/FIRM levels | VEN 0 = on, FIRM low at the rise | same (`VEN_ON 0`) | same; 4.9 prints en: 0 in mode 1 |
| VEN timing | off, 20 ms, on, 10 ms | same | same |
| wake (FIRM) before NCI | HAL: high + 20 ms | **missing in the self-test** | root cause |
| clock (CLK_REQ / OSC_NFC) | clock follows CLK_REQ edges once armed; on the phone `clk_state: 0` in mode 1 | follows CLK_REQ (also samples it at arming) | not needed for I2C (4.9 works with the clock off); no change, no new clock write |
| IRQ | gpa1-2 rising, data ready | same | same |
| I2C clock | hsi2c20: 200 MHz source, 400 kHz, `scl-clk-stretching` | 50 MHz source, div 8, SCL 347 kHz | within 400 kHz; an address NACK is not a timing error; not an NFC file (bus driver) |
| HAL ioctls | WAKEUP/SLEEP drive FIRM outside bootloader, wake lock while awake | same (hw5 `sec_nfc_ioctl()`) | the HAL path already does what 4.9 does |

So the driver's normal-mode path for the HAL needed no change: the HAL raises the wake pin itself
through `SEC_NFC_WAKEUP` before every write. It could not reach the chip on int13-fix only because
the HAL starts with bootloader mode (`device_open()` -> `SET_MODE 2`), refused while G-NFC-BL is
closed; with G-NFC-BL open its normal-mode writes follow the 4.9 sequence above.

## 3. The fix (self-test, `crownlte-sec-nfc.c`)

`sec_nfc_selftest()` now runs the 4.9 + HAL sequence: `sec_nfc_set_mode(1)` (unchanged), the HAL's
`device_wakeup()` (FIRM high, then 20 ms = `WAKEUP_DELAY`), CORE_RESET, CORE_INIT, the HAL's
`device_sleep()` (FIRM low), `sec_nfc_set_mode(0)` (VEN off, FIRM low). FIRM is low at the VEN rise
and goes high >= 10 ms after it, exactly when 4.9 + HAL raise it, so the chip always boots in normal
mode (no bootloader entry; G-NFC-FW/G-NFC-BL unaffected). The FIRM writes are the existing 4.9
WAKEUP/SLEEP pin writes through the expander owner (validated read-back), no new gate.

The self-test records its own timeline (every validated VEN/FIRM write and every NCI write, ms since
the start) and checks it with `sec_nfc_seq_check()`; a violation is a FAIL ("sequence").

Result lines (all of them now carry both responses and the version):

```
hw5 selftest: nfc PASS NCI version 0x10, CORE_RESET_RSP 40 00 03 00 10 00, CORE_INIT_RSP 40 01 .. 45 00 51 02:
    chip firmware 45.00.51; vendor image 45.00.51: exact match yes; HAL comparison (middle byte masked)
    equal -> no update expected; sequence ok
hw5 selftest: nfc FAIL <stage>: CORE_RESET_RSP <n> <bytes>, CORE_INIT_RSP <n> <bytes>: <version>; sequence <verdict> (event <i>)
```

The version is the first 3 of the last 4 CORE_INIT_RSP payload bytes, as the HAL reads it
(0x13c88-0x13cd8). r1 (Sol R1-S1) prints two verdicts: the **exact match** (all three bytes; the
owner's G-NFC-BL rule, hardware-5.md 11.6) and the **HAL comparison**: the HAL's `check_update` for
the firmware image (`nfc_hal_get_update_image()` 0x128a0-0x12974, image type 1, FW_UPDATE_MODE 0)
compares byte 0 and byte 2 only (tail byte 3 is excluded: the firmware-version length is three), masks byte 1 (the `csel` at 0x12930) and updates on any remaining
difference. So 45.01.51 is "exact match NO; HAL comparison equal -> no update expected", while a
difference in byte 0 or 2 is "DIFFERS -> the HAL would update the chip".

CORE_RESET_RSP last byte (NCI 1.0 Configuration Status): the self-test sends CORE_RESET with Reset
Type 0x00 (keep configuration, `20 00 01 00`), so the chip answers `00` (configuration kept). The
4.9 log shows `01` because the HAL's `hal_nci_send_reset()` (0x10550) sends the 4 bytes at .rodata
0x5160, `20 00 01 01`: Reset Type 0x01 (reset configuration), answered with `01` (configuration
reset). Same chip state otherwise; the self-test keeps type 0x00 so it changes nothing in the chip's
RF configuration.

## 4. After a failed transfer (bus and pins)

- Bus: an address NACK ends the message (`exynos5_i2c_xfer_msg()` -ENXIO), the controller gets a
  soft reset and its timing again (the "9810 timing" line). No recovery clocks are sent (those only
  run for a bus found stuck (LOSE) before a transfer), no pin is toggled; the chip saw an address
  phase only. The expander pins are on another bus (hsi2c@10930000), untouched.
- Self-test: every exit (power-on failure, wake failure, CORE_RESET or CORE_INIT failure) goes
  through FIRM low (if it was raised) and `sec_nfc_set_mode(0)`: VEN off, FIRM low, both read back by
  the expander owner; if a write is not confirmed, `ven_unknown`/`firm_unknown` keep the power-off
  retry armed (hw5 r1 S4 / R2-S4). The timeline check also requires the end state VEN off, FIRM low.
- HAL path: unchanged 4.9 semantics (-ERESTART for -EREMOTEIO, the mode stays as the HAL set it,
  close powers off).

## 5. Host test

`tools/testing/crownlte/sec-nfc-seq-test.sh` (ASan/UBSan, -Werror) compiles
`crownlte-sec-nfc-seq.h` unchanged: 3616527 checks, 0 failures (r0: 77564). A: the 4.9 + HAL timeline and the
self-test with its failure exits accepted; R: the hw5 self-test (NCI with FIRM low, the trial's -6)
rejected at its CORE_RESET, and every rule broken alone (VEN rise with FIRM high, < 20 ms off, wake
< 10 ms after the rise, NCI < 20 ms after the wake, NCI with VEN off, FIRM/VEN not left off, an NCI
after the sleep) rejected with its reason and event; T: every timing 0..60 ms around the 10/20/20 ms
limits; V: the version from CORE_INIT_RSP (45 00 51) and malformed responses; C (r1): the phone's
CORE_INIT_RSP byte for byte, a middle-byte-only difference (exact NO, HAL equal), differences in
byte 0 and in byte 2 (both differ), and every version (a, b in steps of 15, c) against the image:
exact implies HAL-equal, HAL-equal iff bytes 0 and 2 match. Mutations (each fails the test): the HAL
comparison also checking the middle byte, ignoring byte 2, ignoring byte 0, and no NCI-asleep rule, no 20 ms wake delay, no 10 ms boot wait, VEN rise with FIRM high allowed, no end-state check, version from the wrong bytes.

## 6. Owner test (hw7 trial)

1. `dmesg | grep -E "sec-nfc|hw5 selftest"`: `hw5 selftest: nfc PASS ... CORE_INIT_RSP ... 45 00 51
   02: chip firmware 45.00.51, equal to the vendor image ...; sequence ok`. That is step 3 of the
   G-NFC-BL procedure (hardware-5.md 11.6). `DIFFERS FROM`: keep G-NFC-BL closed and report.
2. A FAIL line shows the stage, both responses and the sequence verdict; report it with the
   `exynos5-hsi2c 108e0000` lines around it.
3. NFC in Settings stays off with G-NFC-BL closed (bootloader refused), as before.

## 7. Build

- r1: W=1 0/0, Image 58c277a1, the same checks; DTBs unchanged; pack `rom-ram/pack-romram-hw7-r1`,
  PC `trial-romram-20261104\hw7-r1\`.
- W=1 0/0 `crownlte-sec-nfc.c`; Image 19f6162e (0 warnings outside the vendor bcmdhd driver; a second
  make compiles nothing); guard pass; config = `crownlte-int13.config`, stable.
- DTBs: the int13-fix DTBs rebuilt byte-identical (trial 649e5717 packed); no DT change.
- Host tests: `sec-nfc-seq-test.sh`, `sec-nfc-bl-test.sh` and the int13 set.
- Pack `rom-ram/pack-romram-hw7` (int13-fix trial DTB), PC `trial-romram-20261104\hw7\`.

## 8. Phone result and r1

hw7 trial on the phone: `hw5 selftest: nfc PASS NCI version 0x10, CORE_RESET_RSP 40 00 03 00 10 00,
CORE_INIT_RSP 40 01 14 00 02 0e 02 00 03 01 02 03 02 2e 04 ff 10 00 0e 45 00 51 02: chip firmware
45.00.51, equal to the vendor image 45.00.51; sequence ok`. CORE_INIT_RSP is byte-identical to 4.9's.

| # | Finding | Fix |
|---|---|---|
| R1-S1 | one 3-byte memcmp() did not match the HAL's comparison (middle byte masked for a firmware image): 45.01.51 would print DIFFERS though the HAL does not update | `sec_nfc_fw_exact()` (owner rule) and `sec_nfc_fw_hal_equal()` (HAL check_update, bytes 0 and 2) in `crownlte-sec-nfc-seq.h`; the result line prints both; host test C with middle-only, byte-0 and byte-2 differences and three mutations; CORE_RESET_RSP config status 00 vs 01 explained (section 3) |

Later for hw-7 (not done): the abox debug files of hardware-6.md section 3.
