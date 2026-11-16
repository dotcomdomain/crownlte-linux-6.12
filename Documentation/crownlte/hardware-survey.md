# crownlte hardware survey (hw1): every remaining block vs 4.9

Branch `crownlte-hw-1` from `crownlte-integration-10` 4bce5d125 (int10, Sol-approved). Build only;
nothing here has run on the phone.

Sources: 4.9 tree `/root/crownlte-hid-kernel` (defconfig `exynos9810-crownlte_defconfig`, flat DT
`exynos9810-crownlte_eur_open_26.dts` = "DT49" below, line numbers from that file), the Lineage
vendor/system images of the 2026-11-03 backup (read-only mount `rom-ram/testroot`), the int10
trial DTB (decompiled) and `roadmap/ROADMAP.md`.

Gate names used below. A gate is an owner decision that must be given before the code path
runs on the phone. "Refused" means the path is not written at all.

| Gate | What it allows |
|---|---|
| G-HAPTIC | MAX77705 (0x66) MAINCTRL1 bit 7 BIASEN, MCONFIG 0x10 bits LRA/EN/DIVIDER_128; AP PWM timer 1; gpg1-7 motor boost line high |
| G-LED | MAX77705 (0x66) LEDEN 0x30, LED1-3BRT 0x32-0x34, LEDRMP 0x36, LEDBLNK 0x38 |
| G-SPEN-FW | W9018 firmware flashing. **Refused** (no code) |
| G-NFC-PWR / G-NFC-FW | NFC 1.8 V rail (if it is a PMIC LDO the kernel must switch) / NFC firmware update by the vendor HAL |
| G-SD | S2MPS18 LDOs for the microSD card (vmmc/vqmmc) |
| G-CHG, G-FG, G-OTG, G-PD | MAX77705 charger writes, fuel-gauge model writes, OTG boost, PD/CC MCU commands |
| G-PD-FW, G-WPC-FW, G-OIS-FW | firmware updates of the MAX77705 USB-C MCU, the IDT wireless receiver, the camera OIS MCU. **Refused** |
| G-WPC | IDT P9320 wireless receiver writes (FOD, Vout) |
| G-CAMPMIC, G-FLASH, G-IRIS-LED | S2MPB02/S2MPB03 camera rails, the flash LED, the iris IR LED (eye safety) |
| G-CP, G-EFS-RW | modem (CP) boot, any EFS/NV write path (RFS) |
| G-TEE-* | the TEE stages (separate track: tee-t3-design.md) |

## 1. Summary table

Order = recommended implementation order (1 first). "hw1" = done on this branch (build only).

| # | Block | 4.9 driver / DT49 | Vendor consumer (Lineage) | int10 | Missing | Writes / gate | Effort | Order |
|---|---|---|---|---|---|---|---|---|
| 1 | Keys: power, volume, Bixby | `gpio_keys.c`; `gpio_keys` (DT49:12978), pins gpa0-3/4/6, gpa2-4 | `/vendor/usr/keylayout/gpio_keys.kl` (703 = ASSIST) | **none** (no gpio-keys node at all: Android has no power or volume key) | - | SoC GPIO/EINT config, PMU EINT wake mask (S3 code); no gate | S | **hw1 done** |
| 2 | Hall (flip cover) + certify hall | `drivers/input/hall.c`, `certify_hall.c`; `hall`, `certify_hall` (DT49:13044) | framework SW_LID; vendor sensors HAL `sensors.sensorhub.so` HallIC_Sensor (`com.samsung.sensor.hallIC`) reads `hall_detect`; SX9320 compensates on cover close | none | - | SoC GPIO/EINT; no gate | S | **hw1 done** |
| 3 | Vibration motor (+ hub motor callback) | `drivers/motor/max77705_haptic.c` + `sec_haptic.c`; `haptic` (DT49:12681), PWM 0x10510000 ch1, pins vib-pwm/motor-boost-en | `android.hardware.vibrator-service.samsung`: `/sys/class/timed_output/vibrator/{enable,intensity}` | none (S3 has `setSensorCallback()`, no caller) | - | MAX77705 0x66 writes: **G-HAPTIC** | S | **hw1 code, gate closed** |
| 4 | Notification LED (RGB) | `drivers/leds/leds-max77705-rgb.c`; `rgb` (DT49:12612) | `android.hardware.light-service.samsung`: `/sys/class/sec/led/led_blink` ("0x%08x on off") | none | `/sys/class/leds/led_*` (rc chowns, no consumer) | MAX77705 0x66 writes: **G-LED** | S | **hw1 code, gate closed** |
| 5 | S Pen (Wacom W9018) | `drivers/input/wacom/` (5.5k lines + flash); `wacom@56` (DT49:6477) on USI09_I2C | `sec_e-pen.idc`; Lineage touch HAL `/sys/class/sec/sec_epen/epen_gestures` (absent on 4.9 too) | none | AOP/DeX/factory features, touch palm-rejection hook | 3 volatile digitizer commands, GPIO regulator gpm42-0, FWE held low; firmware: **G-SPEN-FW refused** | M | **hw1 done** |
| 6 | Grip sensor (SAR) SX9320 | `drivers/sensorhub/brcm/sx9320.c`; `sx9320-i2c@22` (DT49:6080) on USI03_I2C | `sensors.grip.so` (sensors HAL); RIL has SAR messages but Lineage never sends them | none | SAR path to the modem (userspace) | SX9320 volatile registers | S-M | **hw1 done** |
| 7 | IR blaster | none (no node, no driver, no `android.hardware.ir` in the vendor manifest) | none | - | **does not exist on the Note9** | - | - | n/a |
| 7a | MOBEAM (barcode via prox IR LED) | `CONFIG_SENSORS_SSP_MOBEAM` (hub commands) | `/sys/class/sec/sec_barcode_emul/*` (rc chown); Samsung Pay only | left out in S3 | all | hub commands (volatile) | S | 14 (low value) |
| 8 | microSD | `dw_mmc` exynos; `dwmmc2@11500000` (DT49:9927), CD gpa1-5 | vold: `/devices/platform/11500000.dwmmc2/mmc_host*` (fstab) | **none** | host + CD + rails | S2MPS18 LDO card rails: **G-SD** | M | 1 after hw1 |
| 9 | NFC (S.LSI S3NRN82, `sec-nfc`) | `drivers/nfc/sec_nfc.c`; `sec-nfc@27` (DT49:6347) on USI08 I2C; VEN = PCAL6524 P1_3, FIRM = P1_1 (BT expander), IRQ gpa1-2, CLK_REQ gpa2-6, OSC_NFC clock out, `VDD_NFC_1P8` | `android.hardware.nfc-service.sec`: `/dev/sec-nfc` | expander is driven by the BT code only | all | expander GPIO (shared with BT_REG_ON: one owner needed), clock out, rail **G-NFC-PWR**, HAL firmware update **G-NFC-FW** | M | 2 |
| 10 | eSE (P3, secure SPI 7) | `ese_p3` + `CONFIG_ESE_SECURE` | `/dev/p3` (rc chown); no SE HAL in the vendor manifest | none | all | SPI handed to the secure world; **G-TEE-*** | M | after TEE |
| 11 | Touch extras | `sec_ts` sysfs `/sys/class/sec/tsp/cmd` | Lineage touch HAL (glove, etc.) | touch input only | `sec/tsp/cmd`, `cmd_list`, `cmd_result` | volatile touch IC commands | S | 3 |
| 12 | Display extras: mDNIe, HBM, AOD | `mdnie`, panel | livedisplay HAL `/sys/class/mdnie/*` | panel + brightness | mDNIe, AOD | panel commands (volatile) | M | 4 |
| 13 | USB-C: CC/PD (MAX77705 MCU 0x25), MUIC, typec class, OTG host, water detect | `drivers/ccic/max77705_*` (12k), `drivers/muic/max77705-muic.c`, `usb_notify` | USB HAL: `/sys/class/typec/port0/*`, `/sys/devices/virtual/sec/ccic/water`, `usb_notify/usb_control/usb_data_enabled` | gadget (adb) works; `muic@25` status read only | typec class, role swap, OTG VBUS, PD, water | MCU commands **G-PD**; OTG boost **G-OTG**; 4.9 updates the MCU firmware at boot when older: **G-PD-FW refused** | L | 5 |
| 14 | Charger control (MAX77705 0x69) | `battery_v2/max77705_charger.c` + `sec_battery` | health HAL `/sys/class/power_supply` | read-only + charger WDT kick | input/charge current, float voltage, AFC/PD input, swelling, OTG | **G-CHG** (battery hazard) | L | 6 |
| 15 | Fuel gauge | `max77705_fuelgauge.c` | health HAL | read-only model (int10 battery-ro) | model/QRTABLE writes, learning | **G-FG** | M | 7 |
| 16 | Wireless charging (IDT P9320 `mfc-charger@3b`, CMGP I2C 0x14370000) | `battery_v2/mfc_charger.c` (+ firmware update) | via power_supply | none | all | **G-WPC**; firmware **G-WPC-FW refused** | L | 8 (read-only status first) |
| 17 | MST (Samsung Pay) | `sec-mst` (DT49:13896), MST via the wireless coil | `/dev/mst_ctrl`; Samsung Pay (not on Lineage) | none | all | coil drive via MFC: **G-WPC** | M | 15 (no consumer) |
| 18 | DisplayPort alt mode / DeX | `displayport` + `dp_sec`; `displayport@...` (DT49:5225) | `/sys/class/dp_sec/*`, `/dev/secdp_aux` (rc) | none | all (+ second DECON window, HDCP) | SBU switch via PD MCU **G-PD**; HDCP keys in TEE | XL | 12 |
| 19 | Thermal parity | `exynos_thermal` (TMU 4 zones, power allocator), `sec_thermistor` (AP/batt/USB ADC) | `android.hardware.thermal-service.pixel` (zone names: thermal-hal-names.md) | TMU 4 zones + cpufreq/G3D cooling (int6/7), battery ADC temps | ISP zone cooling, USB-port overheat action (charging), skin/AP thermistor zones, power allocator tuning | none (reads) | M | 9 |
| 20 | Fingerprint (Egis ET5xx, SPI USI00) | `drivers/fingerprint` (`/dev/esfp0`) | `android.hardware.biometrics.fingerprint-service.samsung` + Trustonic TA (disabled in ROM-RAM) | none | driver + TEE | SPI owned by the TEE during auth; **G-TEE-*** | M + TEE | 10 |
| 21 | HRM (MAX86915, I2C 0x57 on the NFC bus) | `drivers/optics/max86915.c` | Samsung Health only | none | all | LEDs (volatile), rail `HRM_1.8V_AP` (PMIC?) | M | 16 |
| 22 | Cameras: 2L3 (wide, dual aperture AK7372), 3M3 (tele), 3H1 (front), OIS MCU, EEPROMs, flash | FIMC-IS2 116k lines + S2MPB02/S2MPB03 camera PMICs | camera provider (32-bit, crashes today without sensors) | none | all | **G-CAMPMIC**, **G-FLASH**, OIS firmware **G-OIS-FW refused** | XL | 13 |
| 23 | Iris (5F1 secure sensor + S2MPB02 IR LED) | secure camera path, `CONFIG_LEDS_IRIS_IRLED_SUPPORT` | iris HAL (not in Lineage) | none | all | **G-IRIS-LED** (eye safety), secure ION, TEE | XL | last |
| 24 | Modem (integrated CP, Shannon SIPC) | `modem_v1` + `mcu_ipc` + `shm_ipc`; `mif_pdata` (DT49:12234) | `cbd`, `rild` (`/dev/umts_*`) | none | all | **G-CP**, **G-EFS-RW** (NV via RFS) | XL | 11 |
| 25 | Audio remainder (amps MAX98512, VTS, offload) | covered by the audio track | | A5b | | G3/G4 (audio track) | | audio track |

## 2. Items implemented in hw1

All are DT opt-ins: each has its own `exynos9810-crownlte-hw1-*.dtsi`, included by the trial DTB
`exynos9810-crownlte-romram-v23a-hw1.dts` (= int10 trial + these). Without the include, int10
behaviour is unchanged.

### 2.1 Keys (power, volume up/down, Bixby)

int10 had **no key input at all**: no gpio-keys node, so Android saw no power or volume key (only
the PMIC long-press reset works, it is in hardware). hw1 adds the 4.9 `gpio_keys` node unchanged
for the generic gpio-keys driver (`CONFIG_KEYBOARD_GPIO=y` was already set):
`exynos9810-crownlte-hw1-input.dtsi`.

- KEY_WINK 703 (Bixby) gpa0-6 wake, KEY_VOLUMEDOWN gpa0-4, KEY_VOLUMEUP gpa0-3, KEY_POWER gpa2-4
  wake, all active low (4.9 flags 15 include OF_GPIO_ACTIVE_LOW); pin groups as 4.9.
- Input device name `gpio_keys` (top-level `label`), so `/vendor/usr/keylayout/gpio_keys.kl`
  applies (703 -> ASSIST, 114/115/116).
- Wake: `wakeup-source` on power and Bixby, as 4.9. S3's EINT wake mask code programs PMU 0x60c
  through `enable_irq_wake()` at suspend; no new code.
- Writes: GPIO CON/PUD/DRV (EINT function) of the four pins, EINT type/filter (irqchip), PMU EINT
  wake mask bits during suspend. No PMIC write, no gate.
- Behaviour change to be aware of: the power key now turns the screen off, so Android will try to
  suspend on a key press as it already did on the screen timeout.

### 2.2 Hall (flip cover) and certify hall

Same dtsi, two more gpio-keys instances (4.9 `hall.c` and `certify_hall.c` are a gpio, an IRQ and a
switch event):

- `hall`: input name `hall`, EV_SW SW_LID on gpa3-6 (pud 1 as 4.9). 4.9 ran with
  `CONFIG_HALL_EVENT_REVERSE=y` (checked in `/root/crownlte-hid-kernel/out/.config`): SW_LID = 1
  when the line is low (cover closed) -> `GPIO_ACTIVE_LOW`.
- `certify_hall`: input name `certify_hall`, SW_MACHINE_COVER = !level on gpa0-2.
- Debounce 50 ms (4.9 settles 10-50 ms in a delayed work). Both wake sources (4.9 calls
  `enable_irq_wake()` unconditionally). gpio-keys reports the current state when the input is
  opened, so the initial cover state reaches Android.
- `/sys/class/sec/hall_ic/hall_detect` and `certify_hall_detect` ("OPEN"/"CLOSE", 4.9 with
  `CONFIG_HALL_NEW_NODE=y`) are kept: the vendor sensors HAL (`sensors.sensorhub.so`,
  HallIC_Sensor) reads them. `drivers/soc/samsung/crownlte-hall-sysfs.c`
  (`CONFIG_CROWNLTE_HALL_SYSFS`) is an input handler on the inputs `hall`, `certify_hall` and
  `gpio_keys`; it opens them (so gpio-keys reports the current state) and answers from the switch
  state kept by the input core. No hardware access. It also prints the self-test lines
  `hw1 selftest: keys PASS input=gpio_keys power=released volup=released voldown=released bixby=released`,
  `hw1 selftest: hall PASS input=hall flip=OPEN|CLOSE`,
  `hw1 selftest: certify_hall PASS input=certify_hall cover=OPEN|CLOSE` (keys FAIL if a code is missing).
  The HAL also names `/sys/devices/virtual/sec/sec_key/hall_detect`, which 4.9 did not create
  either (NEW_NODE); not provided.
- Device paths are virtual (no parent) as 4.9, because the vendor SELinux genfs labels match
  `/sys/devices/virtual/...` (same for timed_output, sec/led, sec_epen, sensors/grip_sensor).
- Writes: GPIO/EINT config of two pins only. No gate.

### 2.3 Vibration motor (MAX77705 haptic) - gate G-HAPTIC, closed in hw1

`drivers/soc/samsung/crownlte-max77705-pmic.c` (`CONFIG_CROWNLTE_MAX77705_PMIC`), I2C client
`pmic@66` on the existing CMGP bus `i2c@14360000` (`exynos9810-crownlte-hw1-max77705.dtsi`).
The int10 battery driver reads 0x66 through the raw adapter, not a client, so there is no address
conflict.

4.9 behaviour reproduced:
- `/sys/class/timed_output/vibrator/enable` (ms, capped by `haptic,max_timeout` 10000; read =
  remaining ms) and `intensity` (0..10000, read format `intensity: N`) for the Lineage vibrator
  HAL (it prefers the timed_output path when `enable` exists).
- PWM timer 1 (TOUT1 on gpp3-1), period 48828 ns, max duty 40527 ns; duty =
  period/2 + (max_duty - period/2) * intensity / 10000; duty == period/2 means no drive and the
  PWM is disabled (4.9).
- Registers: probe/resume BIASEN (MAINCTRL1 bit 7), clear MOTOR_EN at probe, MOTOR_LRA and
  DIVIDER_128 (MCONFIG); run = PWM duty then MOTOR_EN; stop = MOTOR_EN off then PWM off (4.9 order).
- The S3 hub motor callback: `setSensorCallback(true, ms)` on a run with intensity > 0,
  `setSensorCallback(false, 0)` on every stop (4.9 sec_haptic.c:77-81).
- Timer: an hrtimer queues a high-priority work that stops the motor (I2C sleeps); a newer run
  restarts the timer and owns the stop.
- PWM base clock = OSCCLK 26 MHz as 4.9 (`pwm_sclk`); the SFR gate GATE_PWM is held through a new
  optional `pwm-pclk` clock in `pwm-samsung.c` (absent on every other platform).

Fail-safes beyond 4.9:
- Every MAX77705 write goes through one function that checks the gate and a (register, mask)
  allow-list per function, writes only on change and reads back; raw SMBus writes are
  `#pragma GCC poison`ed after it.
- If MOTOR_EN off cannot be confirmed, the PWM keeps running at exactly period/2 (zero net drive
  into the LRA) and a retry runs every 100 ms doubling to 5 s until it is confirmed; suspend is
  refused (-EBUSY) while that is owed; remove/shutdown stop first.
- Sysfs stores validated (intensity > 10000 -> -EINVAL); a run that fails half way is stopped.

**Is "PWM held at 50 % duty" really no drive? (Sol question, answered in r1.)** Not provably.
Maxim has not published the MAX77705 datasheet; the 4.9 source is the only reference, and it
supports, but does not prove, the claim:
- MCONFIG bit 5 = 0 (`EXT_PWM`) selects the external PWM input, bit 7 `MOTOR_LRA` the LRA type,
  `DIVIDER_128` divides the 20.48 kHz input (period 48828 ns) down to the 160 Hz LRA drive.
- `sec_haptic_set_intensity()` maps intensity -10000..10000 to duty `period - max_duty` ..
  `max_duty` with 0 at exactly `period/2`, and 4.9 "off" is duty `period/2`: the driver treats the
  output as bidirectional, proportional to (2 * duty - 1). By that model 50 % is zero drive, and a
  **stopped** PWM (TOUT1 at a static level = 0 % or 100 % duty) is full drive in one direction.
- No I2C-independent cut is known: `VDD_MOTOR_3P3` in the 4.9 DT is never used by the 4.9 driver
  and its rail is unidentified; the function of the gpg1-7 "motor-boost-en" line is undocumented
  and 4.9 never drives it low (its boost callback is a no-op). The fail-safe is only reached when
  the MOTOR_EN clear cannot be confirmed over I2C, so no register path is available then either.

So the 50 % neutral PWM stays as the best available fail-safe (the alternative, stopping the PWM,
is worse by the same model), and r1 makes it testable on hardware: an intensity-0 run now sets
MOTOR_EN with the neutral 50 % PWM running (4.9 stopped the PWM there, the static-level case).
**First test after G-HAPTIC opens:** `echo 0 > intensity; echo 1000 > enable` must give no
vibration and no audible buzz; if the motor moves, the fail-safe is wrong and G-HAPTIC closes
again until it is redesigned.

r1 (R1-S8): probe ownership. The haptic object is published before the first hardware change.
Order: neutral PWM running, pins (TOUT1, boost enable), then MOTOR_EN off, then BIASEN/LRA/
DIVIDER_128 (4.9 cleared EN after BIASEN; r1 clears it first). If MOTOR_EN off cannot be
confirmed, the object stays as a quarantined haptic: never registered, never runs, gate kept
open for that one write, retries 100 ms doubling to 5 s, suspend refused, self-test
`haptic=quarantined-off-owed`. Any later failure (registers, class, device) happens with
MOTOR_EN confirmed off and the PWM stopped, so the object is released; the pins stay in the 4.9
boot state, which 4.9 applied unconditionally. Only lookups (PWM, pins) can defer, before any
write; the LED never defers.

Gate: the `haptic {}` child needs `samsung,g-haptic-armed` and the PWM node must be enabled
(`exynos9810-crownlte-hw1-max77705-armed.dtsi`, built but **not** in any packed DTB). With the
gate closed the driver registers nothing and writes nothing; the probe reads PMICID1, PMICREV,
MAINCTRL1, MCONFIG, LEDEN and prints
`hw1 selftest: max77705-pmic PASS id=.. rev=.. mainctrl1=.. mconfig=.. leden=.. haptic=gate-closed led=gate-closed`.
The pins (TOUT1 function, gpg1-7 boost enable high) are a separate pinctrl state `haptic` selected
only when the gate is open.

Not ported in hw1 (no consumer): 4.9 `multi_freq`, `haptic_engine` packets,
`force_touch_intensity`, `/sys/class/sec/motor`, `haptic_homekey_press/release`, overdrive ratio.
**int15 (integration-15.md): all ported** for 4.9 parity, the home key through
`crownlte_max77705_haptic_homekey()` from the touch driver (AOD force home key); a run now sets
MCONFIG LRA+EN in one write and a stop clears both (4.9 `max77705_haptic.c:73-85`); BIASEN, LRA
and DIVIDER are three writes at init; the hub callback comes after the register write and an
intensity-0 run reports "motor off" to the hub (4.9 `sec_haptic.c:73-85`). The armed DT is split:
`exynos9810-crownlte-hw1-haptic-armed.dtsi` (G-HAPTIC, PWM node, `samsung,tcfg-init`, motor-boost
pin power-down state) and `exynos9810-crownlte-hw1-led-armed.dtsi` (G-LED); the old combined
file includes both. Trial self-test switch `samsung,haptic-selftest`.

### 2.4 Notification LED (MAX77705 RGB) - gate G-LED, closed in hw1

Same driver, `rgb {}` child with the 4.9 values. `/sys/class/sec/led/` (crownlte sec class):
`led_blink` (the light HAL's only LED path: `0x%08x on off`), `led_pattern` (0-6 as 4.9),
`led_brightness`, `led_lowpower`, `led_r`, `led_g`, `led_b`. 4.9 maths kept: per-window-colour
tuning (`_uu/_bk/_wh/...` suffix from `lcdtype=` bits 19:16 on the command line, as 4.9
`get_lcd_info("window_color")`; 0 when absent), current scaling, per-colour ratios, the total
current limit, LEDBLNK/LEDRMP encodings, LED0 (white) unused.

Deliberate difference: brightness values are clamped to 0xff before the LEDxBRT write (4.9
truncated larger values to u8, e.g. `led_r` 255 * 550 % would have written 0x76).

Not provided: `/sys/class/leds/led_{r,g,b}` class devices (init rc chowns them, no consumer;
would need NEW_LEDS/LEDS_CLASS).

Gate: `rgb { samsung,g-led-armed; }`.

**int15 (integration-15.md):** 4.9 parity fixes: `led_r/g/b` apply the colour ratio before the
0xff clamp; `led_lowpower` means low power only for 1; `led_device_type` read as u8;
`led_pattern 0` no longer reloads the current; parse errors return the count as 4.9; `led_blink`
reads signed times and its show checks each colour's enable bits and current; sysfs modes 4.9's
0660/0220; shutdown always turns the LED off (4.9 `leds-max77705-rgb.c:1066-1084`). Trial
self-test switch `samsung,led-selftest`.

### 2.5 S Pen (Wacom W9018)

`drivers/input/tablet/crownlte_w9018.c` (`CONFIG_TABLET_CROWNLTE_W9018`, needs
`CONFIG_INPUT_TABLET`), `exynos9810-crownlte-hw1-spen.dtsi`. Written by a sub-agent from the 4.9
`drivers/input/wacom/` (notes: `/mnt/ssd/hw1/notes-spen.md` on gekko).

- Bus: USI09_I2C `i2c@10910000` behind a no-sw-conf wrapper `usi@109100c0` (the USI10_I2C
  pattern of the BT expander bus), clocks GATE_USI09_I2C / PERIC1_USI_I2C, SPI 435, pins
  gpp5-6/7 function 3. The 4.9 bus option `transfer_delay = 50` is a 50 us gap in the driver.
- Input `sec_e-pen` (matches `/vendor/usr/idc/sec_e-pen.idc`): BTN_TOOL_PEN/RUBBER, BTN_TOUCH,
  BTN_STYLUS, KEY_HOMEPAGE, code 0xfd, ABS_X/Y (4.9 swap/invert), pressure 0..4095, distance,
  tilt +-63, SW_PEN_INSERTED with the 4.9 polarity (1 = pen out; opposite of the uapi comment, no
  consumer found). IRQ gpa3-3 level low, pen detect gpa3-7 both edges.
- `/sys/class/sec/sec_epen/`: `epen_firm_version`, `epen_insert`, three counters, `input` link.
  `epen_gestures` (Lineage touch HAL) is absent on 4.9 too.
- Digitizer writes: only three one-byte volatile commands, all in the 4.9 normal path: `0x3B`
  (garage-only mode) on input close, `0x2D` (leave survey mode) 20 ms after open, `0xEF` (DSP
  reset) when stuck in full scan for 2 s. Everything else is reads (29-byte query, 14-byte
  packets).
- GPIOs: FWE gpm41-0 driven **low** once, never high (4.9 pulsed it high then low; dropped).
  `wacom_3.3v` fixed regulator on gpm42-0 (a GPIO, not a PMIC) stays on from boot; switched only for
  an IC reset (100 ms off, 200 ms settle), shutdown, unbind.
- **G-SPEN-FW refused**: `w9018_flash.c` not ported, no update/checksum sysfs, boot-loader
  address 0x09 never used.
- Left out (Samsung framework only or factory): AOP/screen-off memo, DeX, keyboard cover,
  battery saving, TUI, wireless-charging sense modes, coil open test, BLE-charging reset 0xEA.
- Robustness: 3 tries per transfer; a failed packet read releases the pen and schedules an IC
  reset with backoff 20 ms..60 s; IRQ storm limits (1000/s pen, 100/s detect) park the line and
  resync; suspend releases buttons/touch first; resume re-reads pen detect; unbind safe vs
  IRQ/work.
- Self-test: `hw1 selftest: spen PASS fw=0x.... max_x=... max_y=... pressure=4095 pdct=inserted|removed`
  or `... FAIL stage=<x> err=<n>`.
- Open: no touchscreen palm rejection while the pen hovers (4.9 told sec_ts to change scan mode;
  the 6.12 touch driver has no hook - follow-up item); pen wake only while `sec_e-pen` is closed,
  as 4.9 (never on Lineage).

### 2.6 Grip sensor (SX9320)

`drivers/input/misc/crownlte-sx9320.c` (`CONFIG_INPUT_CROWNLTE_SX9320`),
`exynos9810-crownlte-hw1-grip.dtsi`. Written by a sub-agent from 4.9
`drivers/sensorhub/brcm/sx9320.c` (notes: `/mnt/ssd/hw1/notes-grip.md`); kept out of
`drivers/sensorhub` so the S2 guard is unchanged (it still passes).

- Bus: USI03_I2C `i2c@104c0000` behind a no-sw-conf wrapper `usi@104c00c0`, clocks
  GATE_USI03_I2C / PERIC0_USI_I2C, SPI 405, 400 kHz, pins gpp1-6/7 function 3; chip at 0x28, IRQ
  gpa3-0. No regulator in 4.9 (always-on rail): no PMIC write. Unpowered/missing chip ->
  `hw1 selftest: grip FAIL stage=whoami`.
- Interface as 4.9: input `grip_sensor` (REL_MISC 1 grip / 2 release), `/sys/class/sensors/
  grip_sensor/` with 27 of the 4.9 attributes, created directly on the sensors class (the S2
  allow-list in `sensors_register()` would keep only name/vendor and drop `grip_flush`, which the
  vendor `sensors.grip.so` needs). Not created: `register_write`, `register_read`, `readback`
  (arbitrary register write/dump).
- Writes: SX9320 volatile registers only (soft reset 0x9F=0xDE, the 44-register 4.9 table with
  read-back, threshold/phase/compensation 0x37/0x11/0x03, IRQ enable 0x05, sensor select 0x60,
  `normal_threshold`/`freq` stores, sleep 0x11=0x20 at remove/shutdown). Full list in the notes.
- Consumer chain: `sensors.grip.so` (sensors HAL) -> input `grip_sensor` + `/sys/class/
  sensor_event/symlink/grip_sensor/enable`. The RIL (`libsec-ril-impl.so`) has the grip/SAR
  messages but only the Samsung framework sends them; **Lineage has nothing that forwards grip to
  the modem**, so SAR back-off will need a userspace piece once the modem works (ROM decision).
- Changed from 4.9: kernel sysfs file reads of the hall state replaced by an input handler on
  SW_LID (works with the hw1 hall); compensation on external-power changes instead of USB-C
  notifier events; init inside probe; fixed 4.9 bugs (wrong register for some phases in
  `normal_threshold`/`freq`, unbalanced IRQ on `enable` values other than 0/1, shared register
  table edited in place, global running sum). Invalid stores return errors.
- Robustness: 3 tries per transfer and per init; lost-IRQ recovery; storm/failure mute 5 s
  doubling to 60 s (IRQ and wake); reverse-order unwind; suspend blocks I2C.
- Policy question for the owner: a dead chip stays "released" as 4.9 (SAR-safe would be
  "gripped"; only matters once a SAR consumer exists).

### 2.7 IR blaster

The Note9 has none: no IR node in DT49, no IR driver in the 4.9 defconfig, no
`android.hardware.ir` in `/vendor/etc/vintf/manifest.xml`. The two IR emitters on the phone are the
proximity sensor's LED (MOBEAM barcode emulation through the sensor hub, row 7a) and the iris IR LED
(row 23). Nothing to implement.

## 3. Designs for the gated and remaining items

### 3.1 microSD (G-SD)

4.9 `dwmmc2@11500000`, 4-bit, card detect gpa1-5 (`card-detect = <108 5 15>`, delay 200 ms); the
platform device must be named `11500000.dwmmc2` for the vendor fstab (`voldmanaged=sdcard:auto`).
Port: mainline `dw_mmc-exynos` with a 9810 compatible (clock/CIU, SDR104 tuning tables from DT49),
the S2MPS18 card rails as regulators through the sealed ACPM write policy (two new rails: G-SD),
CD as a GPIO with wake. Risk: card power sequencing; reversible. First stage can be read-only
(rails as left by the bootloader if it powers the slot; verify by reading the LDO registers).

### 3.2 NFC (G-NFC-PWR, G-NFC-FW)

`sec_nfc.c` is small (char device `/dev/sec-nfc`, ioctls for power/firmware mode, I2C read/write
pass-through, IRQ gpa1-2, clock request gpa2-6). Dependencies: (1) one owner for the PCAL6524
expander (BT_REG_ON P0_7 and NFC VEN P1_3/FIRM P1_1 are on the same chip; the BT code writes it
with its own error latch) -> a small expander gpiochip with BT as a consumer; (2) USI08 I2C bus
(`hsi2c@108E0000`, a USI in I2C mode, SW_CONF write like the touch bus); (3) OSC_NFC clock out;
(4) `VDD_NFC_1P8` (also the HRM I2C pull-up) - check whether the bootloader leaves it on; if the
kernel must switch it: G-NFC-PWR. The vendor HAL updates the NFC firmware when the file in
/vendor differs from the chip: G-NFC-FW (the kernel can refuse the firmware-mode ioctl until the
gate is open). Effort M.

### 3.3 USB-C / PD / OTG / water (G-PD, G-OTG, G-PD-FW refused)

Port `max77705_usbc` as an AP-side driver of the MCU at 0x25 behind an opcode allow-list (read
opcodes first: CC status, PD status, water). Expose the typec class (`/sys/class/typec/port0`) that
the USB HAL needs; `usb_notify` `usb_data_enabled`; `sec/ccic/water`. OTG host needs the MAX77705
charger OTG boost (G-OTG). The 4.9 boot-time MCU firmware update is not ported. Effort L.

### 3.4 Charger, fuel gauge, wireless (G-CHG, G-FG, G-WPC, G-WPC-FW refused)

int10 reads everything and kicks the charger watchdog. Next: register-by-register parity of the
4.9 charger init (input current, charge current, float voltage, top-off, recharge, swelling) as a
read-only diff first, then gated writes (G-CHG). Wireless: read-only P9320 status (Vout, Iout,
operating mode) on the CMGP bus 0x14370000 first; FOD and Vout writes (G-WPC); never the firmware
path.

### 3.5 Modem (G-CP, G-EFS-RW)

As ROADMAP row "Modem": back up EFS/sec_efs/cpefs (done 2026-11-03), boot CP from a RAM PID1 with
RFS read-only. XL.

### 3.6 Cameras, iris (G-CAMPMIC, G-FLASH, G-IRIS-LED, G-OIS-FW refused)

Last. Sensor ID reads over the camera I2C buses first.

### 3.7 Thermal parity (no gate)

Map the 4.9 power-allocator zones and the sec_thermistor ADC channels (AP, battery, USB) to thermal
zones with the names the Pixel thermal HAL config expects (thermal-hal-names.md); USB-port
overheat must stop charging (needs G-CHG).

### 3.8 Touch and display extras (no PMIC gate)

`/sys/class/sec/tsp/cmd` command set used by the Lineage touch HAL (glove mode etc.) and mDNIe for
livedisplay: volatile IC commands only.

## 4. Build

Commits on `crownlte-hw-1` (from 4bce5d125):

```
e87fd4f12 pwm: samsung: optional pwm-pclk SFR clock
ced1f72ce crownlte hw1: MAX77705 haptic + RGB LED (gated), 4.9 hall sysfs and input self-tests
7eedb7e87 Input: crownlte W9018 S Pen digitizer, input only
fa6979a99 Input: crownlte SX9320 grip (SAR) sensor
f70bbee5f arm64: dts/configs: crownlte hw1 trial DTB and config
(this doc)
```

- Config `arch/arm64/configs/crownlte-hw1.config` = `crownlte-int10.config` + `PWM`,
  `PWM_SAMSUNG`, `INPUT_TABLET`, `CROWNLTE_MAX77705_PMIC`, `CROWNLTE_HALL_SYSFS`,
  `TABLET_CROWNLTE_W9018`, `INPUT_CROWNLTE_SX9320` (nothing else changes after olddefconfig).
  sha256 c16b339a.
- W=1 (forced rebuild): 0 warnings, 0 errors on `crownlte-max77705-pmic.c`,
  `crownlte-hall-sysfs.c`, `pwm-samsung.c`, `crownlte_w9018.c`, `crownlte-sx9320.c`.
- Full Image: 0 warnings, 0 errors; re-make 0 CC. Image sha256 4e1acf5e.
- `scripts/crownlte-shub-guard.sh s2 drivers/sensorhub`: pass.
- DTBs (rom-ram/src/build-dtb.sh, same 36 dtc warnings as int10, none new):
  - `exynos9810-crownlte-romram-v23a-hw1.dtb` 93157c30 (packed): no `g-*-armed` property, PWM node
    disabled;
  - `...-hw1-gates-open.dtb` 4f424b15 (compile check only, **not packed**);
  - the int10 trial DTB rebuilt from this tree is byte-identical to the int10 r4 pack (89981283).
- Pack `rom-ram/pack-romram-hw1`: recovery.img 220b9b1b (68,149,248 bytes), manifest 64689a32,
  ramdisk build-37 8c6bdaee (unchanged: no HAL needed a ramdisk or EFS_RO_DIR change; the PID1
  ignores input), loader e0361551, shim bbea9590, restore RECOVERY 8763860c.
  PC copy: `C:\Users\Patrick\tools\trial-romram-20261104\hw1\`.

## 5. Owner test plan (hw1 trial DTB)

Boot the pack as every ROM-RAM trial (RECOVERY only, restore 8763860c afterwards). All int10
checks still apply. Then:

1. Boot log: `dmesg | grep "hw1 selftest"` must show, with no FAIL:
   `keys PASS ... power=released volup=released voldown=released bixby=released`,
   `hall PASS ... flip=OPEN` (CLOSE if a flip cover is closed), `certify_hall PASS ...`,
   `max77705-pmic PASS id=.. rev=.. ... haptic=gate-closed led=gate-closed`,
   `spen PASS fw=0x.... ... pdct=inserted` (pen docked), `grip PASS whoami=0x2? ... verify=44/44`.
   Also `dmesg | grep -iE "usi@10910000|usi@109100c0|usi@104c00c0|USIv2"` shows
   `sw_conf=none` lines for the two new buses and no `readback failed`.
2. Keys: `getevent -lt` while pressing power, volume up/down and Bixby: KEY_POWER, KEY_VOLUMEUP,
   KEY_VOLUMEDOWN and code 02bf on device `gpio_keys`; in Android: volume panel, power turns the
   screen off/on, Bixby starts the assistant (ASSIST). Screen off -> wait 30 s -> power wakes it.
3. Hall: close/open a flip cover (or hold a magnet near the top right of the screen): `getevent`
   on `hall` shows SW_LID 1/0; `cat /sys/class/sec/hall_ic/hall_detect` reads CLOSE/OPEN. Certify
   cover (if available): `certify_hall`, SW_MACHINE_COVER.
4. S Pen: `getevent -lp` lists `sec_e-pen` (axes, BTN_TOOL_PEN, switch 000f). Hover, touch, side
   button, eraser end; draw in a notes app; corners map like finger touch. Pull the pen: switch 1,
   `cat /sys/class/sec/sec_epen/epen_insert` = 0; dock: 0 / 1. After a minute of drawing,
   `i2c_fail_count` and `abnormal_reset_count` stay 0. Suspend with the pen touching -> no stuck
   line after wake.
5. Grip: `cat /sys/class/sensors/grip_sensor/name` = SX9320, `vendor` = SEMTECH;
   `echo 1 > /sys/class/sensor_event/symlink/grip_sensor/enable`, `getevent -l`: hold the phone
   edges -> REL_MISC 1, release -> 2 (20 times); `ch_state`, `raw_data` change. Plug/unplug the
   charger: one compensation each. `/proc/interrupts`: no storm on the grip/pen lines.
6. MAX77705: nothing to test with the gates closed; check `ls /sys/class/timed_output` and
   `/sys/class/sec/led` are absent (as int10) and the self-test register values.
7. Suspend: with all of the above bound, one screen-off suspend/resume cycle; keys and the cover
   wake the phone; no `refusing suspend` lines.

Opening G-HAPTIC / G-LED (owner decision, a later pack): include
`exynos9810-crownlte-hw1-max77705-armed.dtsi`. Tests then: `echo 200 >
/sys/class/timed_output/vibrator/enable` (pulse), intensity 0/5000/10000, haptic feedback in
Android; `echo "0x00ff0000 500 500" > /sys/class/sec/led/led_blink` (red blink), `led_pattern`
0-6, notification LED from Android; check `mconfig` returns to MOTOR_EN off after every pulse.

## 6. What remains

| Item | Next step | Gate |
|---|---|---|
| Vibrator, notification LED | run hw1, then a pack with the armed dtsi | G-HAPTIC, G-LED |
| microSD | dw_mmc 9810 port, CD, rails | G-SD |
| NFC | expander gpiochip shared with BT, USI08 I2C, sec_nfc | G-NFC-PWR, G-NFC-FW |
| Touch `sec/tsp/cmd`, S Pen palm rejection hook | sec_ts y771 command set + pen-active hook | none |
| mDNIe / AOD | panel driver | none |
| USB-C typec/PD/OTG/water, DP/DeX | MCU opcode allow-list, typec class | G-PD, G-OTG (G-PD-FW refused) |
| Charger, fuel gauge, wireless, MST | read-only diffs vs 4.9 first | G-CHG, G-FG, G-WPC (G-WPC-FW refused) |
| Thermal parity | zones + HAL names | (G-CHG for the USB overheat action) |
| Fingerprint, eSE | after the TEE track | G-TEE-* |
| Modem | CP boot with RFS read-only | G-CP, G-EFS-RW |
| Cameras, iris | last | G-CAMPMIC, G-FLASH, G-IRIS-LED (G-OIS-FW refused) |
| Grip -> modem SAR | userspace piece (ROM) once the modem works | - |
| MOBEAM, HRM | low value (no Lineage consumer) | - |
| Daily DTB | built in r1 (`exynos9810-crownlte-hw1.dts`), not packed | - |

## 7. r1 (Sol R1 on 4a413b369: CHANGES, 2 should + 7 nits)

| Item | Fix | Where |
|---|---|---|
| R1-S1 should | System suspend now always enters the 4.9 screen-off state (garage survey 0x3B, pen + pen-detect wake armed) whatever the evdev open count (Android keeps `sec_e-pen` open across display off); resume restores what the open count wants (0x2D 20 ms later via resume_work if open). Wake is armed only on a powered IC confirmed in survey, never on a parked IRQ; survey packets count as wake events only after `.suspend` finished (`wake_live`), a pdct edge during `.suspend` still aborts it; `.resume` takes the 3 s wakeup event itself when `pm_wakeup_irq()` is ours. Never fails the suspend; recovery runs after resume | `crownlte_w9018.c`: `w9018_wake_arm()` :287, `w9018_apply()` :992, `w9018_suspend()` :1463, `w9018_resume()` :1505 |
| R1-S2 should | Re-enabling `onoff` forces a fresh report (STAT0 read; unreadable -> the tracked state), as enable does; REL_MISC is not deduplicated by the input core | `crownlte-sx9320.c`: `sx9320_check_status()` :589, `onoff_store()` :1176 |
| R1-S3 nit | Failed IRQ reads retry at 100/200/400/800 ms, the 5th goes to the existing mute backoff; a failure while disabled resets the count and schedules nothing | `crownlte-sx9320.c`: `sx9320_irq_work_func()` :641 |
| R1-S4 nit | A read-back mismatch fails the init attempt (3 attempts); after the threshold and PHEN writes all 44 registers are re-read against their final values before compensation and before the device is exposed; self-test `FAIL stage=verify` | `crownlte-sx9320.c`: `sx9320_final_val()` :430, `sx9320_init_chip()` :447, probe :1626 |
| R1-S5 nit | `w9018_set_survey()` returns its error; `w9018_reset_restore()` fails when the garage 0x3B fails, so recovery keeps retrying with its backoff | `crownlte_w9018.c` :627, :668 |
| R1-S6 nit | A failed power-off (regulator disable) fails the reset, which is retried whole with backoff; a reset reports success only after a real power cycle | `crownlte_w9018.c` `w9018_reset_restore()` :668 |
| R1-S7 nit | A failed DSP reset 0xEF sets the reset flag and schedules hardware recovery | `crownlte_w9018.c` fullscan work (~:810) |
| R1-S8 nit | Haptic probe ownership and quarantine (section 2.3); intensity-0 run uses the neutral 50 % PWM | `crownlte-max77705-pmic.c`: `mx_haptic_pwm_neutral()` :285, run :390, probe :547-:610, caller :1085, resume :1171, self-test :1050 |
| R1-S9 nit | `sx9320_get_data()` returns an error and commits measurements only after the select write and all six reads succeed; `raw_data`, `reset`, `menual_calibrate` return the error; IRQ/debug paths skip the sample (the STAT0 event is still delivered) | `crownlte-sx9320.c` :519, callers :617, :744, :1006, :1041, :1075 |

Also found and fixed by the r1 sub-agents: suspend aborted by the IC's own survey packets; pen
wake event lost when the IRQ thread runs after `.resume`; reset backoff collapsing on good packet
reads; a park racing a reset start; duplicate resets; open/close before the end of probe dropped
(W9018). Enabling while `onoff` = 0 left a stale state; `menual_calibrate` printed 0 on an I2C
error (SX9320).

New risk (R1-S4): the 4.9 driver only logged read-back mismatches. If a register reads back
differently on the real chip (reserved bits), the grip probe now fails `stage=verify err=-5`;
the `reg/final reg 0x..` dmesg lines name it.

Daily DTB (Sol request): `exynos9810-crownlte-hw1.dts` = int10 daily + hw1-input, hw1-spen,
hw1-grip, hw1-max77705 (gates closed). c68265a1, built, not packed. The int10 daily DTB rebuilt
from this tree is byte-identical (134f46d4).

r1 build: config unchanged; W=1 0/0 on the five files; Image 0 warnings, db51822a; guard pass;
trial DTB unchanged 93157c30 (r1 changed no DT used by the trial); gates-open 4f424b15. Pack
`rom-ram/pack-romram-hw1-r1` (same ramdisk build-37), PC `trial-romram-20261104\hw1-r1\`.

Extra r1 test-plan checks: `dmesg | grep "suspend: survey"` shows `survey 1 wake pen 1 pdct 1`
on a screen-off suspend; pulling the pen out while suspended wakes the phone;
`/sys/power/suspend_stats` shows no aborts from the pen; grip `verify=44/44` in its self-test;
`echo 0 > /sys/class/sensors/grip_sensor/onoff`, grip the phone, `echo 1 > .../onoff` -> one
REL_MISC 1 report.

## 8. r2 (Sol R2 on b1ebbbb78: R1-S2/S3/S5-S9 resolved; two items)

| Item | Fix | Where |
|---|---|---|
| R2-S1 (R1-S1) | Survey-entry packets can no longer abort the suspend. Each pen IRQ thread samples `wake_live` with acquire **before** it reads the packet and uses that snapshot, so a thread that started before wake accounting was published never counts its packet. `.suspend`, after entering survey and arming wake, lets the thread drain the entry packets (waits while the IRQ line stays asserted, bounded 100 ms, 5 ms polls; skipped when the IC is off or the IRQ parked), then `synchronize_irq()`, then publishes `wake_live` with release. A line still asserted past the bound is a pen at the panel: its next packet counts (genuine wake, logged). Pen-detect wake events are unchanged (their thread always counts) | `crownlte_w9018.c`: :82, :864, :895, `w9018_survey_settle()` :1480, `w9018_suspend()` :1531 |
| R2-S4 (R1-S4) | Both verification passes compare `(read ^ expected) & mask` with the reserved-bit masks of the Semtech SX9320 register table (05:7f 06:7f 20:f0 23:01 26:01 28:3f 29:3f 2a:3f 2b:7f 2d:0f 30:3f 31:3f 34:7f 35:7f 42:1f 45:0f 46:3f 4d:7f 50:3f, others 0xff); differences only in reserved bits are logged at debug level, once per device (until an init succeeds) | `crownlte-sx9320.c`: `sx9320_reg_mask()` :434, `sx9320_verify_bad()` :459, passes :514, :542, :552 |

r2 build: config unchanged; W=1 0/0 on the five files; Image 0 warnings, a7c2007a; guard pass;
DTBs unchanged (trial 93157c30, daily c68265a1, gates-open 4f424b15; int10 trial/daily
byte-identical). Pack `rom-ram/pack-romram-hw1-r2`, PC `trial-romram-20261104\hw1-r2\`.
