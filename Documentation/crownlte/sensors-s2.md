# crownlte sensor hub stage S2: vendor lhd + sensors HAL on 6.12

Branch `crownlte-sensors-s2`, from `crownlte-sensors-s1` cf33b94bc (S1 passed on hardware on
2026-11-14, pack ec6f099a). Ramdisk branch `romram-adb-shub` in `rom-ram/src`. Build only:
nothing here has run on the phone yet. Design: `roadmap/sensors-design.md`, sections 2, 3, 5 (S2)
and 6.

S2 runs the 4.9 sensor stack unchanged above the kernel. The vendor `lhd` powers the BCM47752
through `mcu_power` and `GPS_PWR_EN`, then streams the ESW RAM patch from `/dev/bbd_patch` over
`/dev/ttyBCM` into chip RAM (the same transfer 4.9 makes on every boot). The kernel SSP driver
then initialises the hub, and the vendor sensors HAL reads the sensors through IIO, `/dev/batch_io`
and `/dev/ssp_sensorhub`. The owner decisions of 2026-11-14 are enforced in code, and each
one prints a log line (section 4).

## 1. Commits

Kernel (`crownlte-sensors-s2`):

| Commit | What |
|---|---|
| ee8608b9a `sensorhub: verbatim import of the 4.9 BCM47752 SSP/BBD built set (not built)` | provenance: the files of the 4.9 build that 4.9 compiled, plus `q_os/bbd_patch_file_crown.h` (sha256 27defc4f...596c4). `bcm_gps_mem.c` and unbuilt variants are not imported |
| 016464e2f `iio: buffer: opt-in 4.9 SSP record layout` | `CONFIG_IIO_SSP_LEGACY_LAYOUT` + `iio_device_set_ssp_legacy_layout()`: for flagged devices only, an empty scan mask with `scan_timestamp` is accepted and the record gets no final `ALIGN()` |
| eeda7f277 `gps: crownlte GPS_PWR_EN writes through the in-kernel claimant` | DT `samsung,gps-pwr-en-claimant-gated`, `crownlte_gps_pwr_en_user_gate()` |
| 037acb37b `sensorhub: crownlte BCM47752 stage S2` | the 6.12 adaptation, the S2 glue `crownlte_shub_s2.c`, guards G1-G8, Kbuild |
| 2d85cde0d `arm64: dts: crownlte: ROM-RAM int7 + sensor hub S2 DTB` | `exynos9810-crownlte-romram-shub-s2.dtsi` + the trial DTS |
| e00737504 `arm64: configs: crownlte sensor hub S2 kernel config` | `crownlte-shub-s2.config` = S1 config + `crownlte_shub_s2.fragment` |
| c38b8f945 `sensorhub: S2: undo the ttyBCM IRQ wake only if it was enabled` | no "Unbalanced IRQ wake" WARN on lhd close |
| f84eca617 `sensorhub: S2: do not log the accel calibration values` | device data stays out of the log |
| (this file) | `Documentation: crownlte sensor hub stage S2` |

Ramdisk (`rom-ram/src`, branch `romram-adb-shub` from `romram-adb` 750d9fb): ca375b9 `romram
SHUB_S2: lhd/lhd.conf pins and the sensor hub calibration feed`.

The S1 configuration does not build on this branch: the S1 guard mode forbids the char devices
and the patch file that S2 adds. S1 stays on `crownlte-sensors-s1`.

## 2. What runs

Kernel (DT `spi@13ac0000/sensorhub@0`, `ssp,BCM4773`):

1. `bcm_spi_probe()` (`bbdpl/bcm_gps_spi.c`) defers until the gps driver and the sealed ACPM write
   policy exist. It then checks that SW_CONF reads SPI and USI_CON is out of reset (no bus access
   otherwise), takes MCU_REQ (driven 0), MCU_RESP and HOST_REQ (level IRQ "ttyBCM", left disabled
   until `/dev/ttyBCM` is opened) and registers `/dev/ttyBCM`.
2. `bbd_init()` (`bbdpl/bbd.c`) checks the patch pin (G2) and creates `/dev/bbd_sensor`,
   `/dev/bbd_control`, `/dev/bbd_patch` (dynamic major; userspace uses the names), `/sys/bbd/*` and
   the PM notifier.
3. `ssp_bbd_probe()` (`ssp_dev.c`, called directly instead of through the 4.9 "dummy" spi_device):
   - the S2 glue: claims GPS_PWR_EN, creates `/sys/class/sec/sensorhub/mcu_power` and
     `<spi20.0>/efs_cal/`;
   - the 4.9 `ssp_probe()`: AP_SLEEP (gpa0-5) driven 1; 26 IIO devices with the 4.9 record layout
     under `13ac0000.spi/spi_master/spi20/spi20.0` (the path the vendor ueventd and SELinux
     use); `/dev/batch_io`; `/dev/ssp_sensorhub` and the input device `ssp_context`; the Samsung
     `sensors` class (attribute allowlist); the 5 s debug timer;
   - a passive report scheduled at 150 s uptime.

ROM-RAM PID1 (build-33):
- After the manifest check, PID1 re-hashes `/vendor/bin/hw/lhd` and `/vendor/etc/sensor/lhd.conf`
  against the pins (G6) and stops the ROM stage on any mismatch.
- It makes `/mnt/vendor/efs` a read-only RAM tmpfs holding the build-32 files, the FactoryApp
  files the HAL reads (`version`, `predefine0..15`) and the calibration that 4.9's kernel read
  (`gyro_cal_data`, `baro_delta`).
- It writes `gyro_cal_data` and `baro_delta` once into `<spi20.0>/efs_cal/`, then writes `seal`.

Android (vendor, unchanged): `init.gps.rc` starts `lhd` (user gps, group system) and `gpsd`
(class main). The sensors HAL (`android.hardware.sensors@1.0-service`, `hals.conf` ->
`sensors.sensorhub.so`) opens the IIO devices.

GNSS: `gpsd` talks only to lhd (pipes and sockets), and lhd sends its GNSS RPCs over the same
stream frames. GNSS therefore needs no kernel code and causes no kernel-originated write
beyond what is listed in section 3. It is not disarmed, and it is **not tested in S2**: the
GNSS core powers up only on a location request (`bbd_control : GPSD:CORE_ON`).

## 3. Every hardware write and its gate

Anything not listed is a read. "As S1" means unchanged from `sensors-s1.md` section 3.

| When | Write | Gate / why it is safe |
|---|---|---|
| boot | CHUB sysreg SW_CONF = SPI, USI_CON reset clear, SPI controller init, the S1 pin groups, CS gph0-3 high, MCU_REQ gph0-5 = 0, GPS_PWR_EN gpg0-2 = 0 | as S1 |
| boot | gpa0-5 (AP_SLEEP) pin group: function output, pdn output0 (4.9 `ssp-batch-wake-irq`, DTS49 423-431); then driven 1 | as 4.9 `ssp_parse_dt()`. gpa0-5 has no other user in the int7 DT |
| boot | HOST_REQ gpa1-7: `request_irq(level high)` programs the alive EINT for that pin, then disabled | as 4.9 `bcm_spi_probe()`. First IRQ use of this pin on 6.12 (S1 only read the level) |
| lhd: `mcu_power` 0/1 | S2MPS18 L37CTRL 0x6e bits 7:6 (0x2c <-> 0xec) | only `crownlte_shub_s2_mcu_power_set()` -> the ACPM exact-rail policy proven in S1: DT `samsung,acpm-shub-power` + sealed `shub_rail`; type 1 / reg 0x6e / mask 0xc0 / value 0xc0 or 0x00 only; vsel must read 0x2c; read-back; **at most 4 "on" per boot** (lhd start + 3 restarts). "0" first drops GPS_PWR_EN, then the rail |
| lhd: `GPS_PWR_EN/value` 0/1 | gpg0-2 | the S2 driver holds the claim. A user write is refused without a claimant, and a 1 is refused while LDO37 is off. Every write is logged |
| every transfer | MCU_REQ pulses (hello/bye) | 4.9 `bcm477x_hello()` |
| every `/dev/ttyBCM` open | 32 SSI debug frames: indirect AHB **reads** of 16 HSI words | as S1 (4.9 `bcm_spi_open()` dump) |
| lhd traffic | SSI **stream** frames (control byte 0x58/0x70, set by the kernel): lhd's RPCs, including the ESW RAM patch to chip RAM 0x00800161 | G2/G5/G6 below. The patch is volatile and byte-identical to 4.9's (owner-approved 2026-11-14) |
| PZC error with FC retries | SSI debug write-1-to-clear of HSI_ERROR_STATUS (0x2c, value 0x17) | the only kernel debug-mode write (G4), as 4.9 `bcm_ssi_chk_pzc()` |
| hub init and HAL use | SSP messages through lhd: sensor positions, glass type, mag matrix and cal, thermistor table, time, gyro/accel cal, prox thresholds, light coefficients, enable/delay/batch, context-library instructions | 4.9 normal-operation commands only. Factory, self-test, register-write, dump and injection paths are unreachable (section 4) |
| suspend / resume | AP_SLEEP 0 -> 1 pulse; `MSG2SSP_AP_STATUS_RESUME` | as 4.9 `ssp_suspend()`/`ssp_resume()` |
| `/dev/ttyBCM` open | `enable_irq_wake(HOST_REQ)` (software wake mask) | as 4.9. The EINT wake mask register itself is S3 |

No PMIC register other than L37CTRL bits 7:6, no voltage, no other rail, no storage, no `/efs`
and no hub flash is ever written. The BCM47752 has no flash: ROM + RAM patch (design 1.6).

## 4. Hard guards and the owner's mitigations, with their log lines

| # | Guard | Where | Log |
|---|---|---|---|
| G1 | Build guard, `scripts/crownlte-shub-guard.sh s2`, runs before every hub object: no `update_mcu_bin forced_to_download ssp_dl bootloader request_firmware* mcu_update bbd_urgent_patch bcm_filsafe_reset_CPU bcm_reg32Iwrite RegWrite`, no kernel file I/O (`filp_open vfs_read/write kernel_read/write kernel_read_file* set_fs get_fs KERNEL_DS`), no `bbd_reliable bbd_sio bbd_ssi_spi_debug_write ssp_data_injection`; the only patch file is `bbdpl/q_os/bbd_patch_file_crown.h` | Kbuild | `GUARD drivers/sensorhub (s2)` |
| G2 | `/dev/bbd_patch` is created only if `bbd_patch[]` is 851,283 bytes with sha256 `5568dff066916b1092f4e5971bf400731eea0800abc08177d15410a808020537` and its header names `AsicVersion=0x004775B0`, `Name=bcm_sensorhub_a1`, `Type=Application`, `PatchAddress=0x00800161`. Verified offline: the header compiles to exactly that | `bbd.c` | `[SSPBBD] bbd: patch sha256 ok (...)` or `bbd: patch hash mismatch ... refusing: no /dev/bbd_patch` |
| G3 | `bbd_patch` and `bbd_sensor` refuse write opens (no `.write` either); the control write is NUL-terminated | `bbd.c` | `bbd: bbd_patch opened for write: refused` |
| G4/G5 | One allowlist in `bcm_spi_sync()`, the only path to `spi_sync()`. Stream frames pass (kernel-built control byte). Debug frames must be the 4.9 indirect read of the 4 HSI blocks (8 + 12 bytes), the HSI_ERROR_STATUS read (3 + 4) or its W1C (4). Anything else: WARN_ON_ONCE, -EPERM, not sent. The generic register writers, the ROM GetVersion RPC, the failsafe reset and the RNG debug read are gone. lhd's `SSI/PZC/RNG/SSP/BBD:DEBUG=1` and `SSP:DEBUG_TIME=1` controls are refused | `bcm_gps_spi.c`, `bcm_gps_regs.c`, `bbd.c` | `SSI frame refused by the S2 allowlist`; `bbd: control "..." refused` |
| G6 | lhd binary and config pinned: build time (`gen_payload.py SHUB_S2=1`) and boot (manifest + `/crownlte/shub-pins`, PID1 stage `shub-pins`); lhd.conf must have `LhePatch=/dev/bbd_patch`, last `LheMaxMcuResetTries=3`, the 4.9 GPIO paths and no `UrgentPatch` | rom-ram | `crownlte-romram: shub pin /vendor/bin/hw/lhd 318024 bytes sha256 b31c1080...: ok` (and lhd.conf) |
| G7 | No kernel file I/O. Calibration loaders read the write-once RAM import. Calibration the hub sends back (gyro, mag) stays in RAM. Light coefficients come from the in-kernel table (identical to what 4.9 wrote to `predefine*`). MCU, register and PCM dumps are not stored. Calibration values are not logged | factory/*, ssp_* | `efs_cal/... imported`, `... kept in RAM only (/efs is not written)` |
| G8 | PMIC: the S1 exact-rail policy, unchanged; `mcu_power` is its only S2 user | `acpm_mfd.c` | `ACPM-MFD: shub rail update reg=0x6e ...` |
| M1 | Factory/self-test/register-write/injection off. `sensors_register()` creates only `name`, `vendor`; on `ssp_sensor`: `enable ssp_flush ssp_control mcu_rev mcu_name sensor_state reset_info bcm_minidump`; on `hidden_hole`: `hh_check_coef` (the HAL writes it to resend the light coefficients) and read-only `hh_ext_prox_th`. So `mcu_reset` (a read resets the hub), `mcu_test`, `mcu_sleep_test`, `enable_irq`, `sensor_dump`, `thermistor_channel_*`, every selftest/calibration/raw/register attribute and the barcode emulator do not exist. No `/dev/ssp_data_injection`. `/dev/ssp_sensorhub` forwards only context-library instructions (0xB1, 0xB2, 0xC1, 4, 5) and the 4.9 range-checked status notices; 4.9 forwarded any other first byte to the hub as a raw command | `sensors_core.c`, `ssp_sysfs.c`, `ssp_sensorhub.c` | `[SENSOR CORE] <dev>: N attributes, M factory/test attributes not created (S2 policy)`; `instruction 0x.. refused (S2 allowlist)` |
| M2 | Bounded resets. The kernel makes at most 3 hub resets per boot (LHD kill or RESET_REQ, from the debug timer, transfer timeouts or the 10 s patch timer), then leaves the hub down until reboot. The LHD killer holds a pid reference (no use-after-free). LDO37 allows at most 4 "on" per boot. lhd's own limit is 3 (pinned conf) | `bbd.c`, `acpm_mfd.c` | `bbd: reset request from sensor hub (n of 3, ...)`; `hub reset request refused: limit 3 reached` |
| M3 | Calibrated from a read-only RAM copy of /efs. The HAL reads `/efs/FactoryApp/{version,predefine*}` from the read-only tmpfs. The kernel gets `gyro_cal_data` (25 B) and `baro_delta` (1 B) through `efs_cal/`: each slot accepts one write of the right size, nothing after `seal` or after the first hub init, and only root (0200) can write. `calibration_data` and `hw_offset` are absent on this phone (4.9 ran accel cal 0,0,0 too) | `crownlte_shub_s2.c`, rom-ram | `efs-ro: kernel cal gyro_cal_data: 25 bytes ok`; `efs_cal sealed (writer): 2 of 4` |

Residual risk (design section 6): from the kernel it cannot be proven that lhd's proprietary RPC set
has no non-volatile command. This is mitigated because the lhd binary, lhd.conf and the patch are
byte-identical to what the owner's 4.9 runs on every boot (G2, G6).

## 5. Hash pins and artifacts

| Item | sha256 |
|---|---|
| RAM patch served by `/dev/bbd_patch` (851,283 bytes) | 5568dff066916b1092f4e5971bf400731eea0800abc08177d15410a808020537 |
| `bbd_patch_file_crown.h` | 27defc4f0f9b4b50525f523b33288fd10e26812b3ea9edcc3363ad926f6596c4 |
| `/vendor/bin/hw/lhd` (318,024 bytes) | b31c108021a42b641dfd09bf3b0c94b593c5a4fd5092a54f1d6df378d3931032 |
| `/vendor/etc/sensor/lhd.conf` (1,263 bytes) | 19a120f1b0076fa1491d8a254394879bc8fc9b767fdcd97fbb155f413d73eb0d |
| Image (f84eca617, `/mnt/ssd/shub/out`) | 9a44c328ad5e11b442f7dbf88107959e28d17e453577ae4866f96243b33e3ae2 |
| config (`crownlte-shub-s2.config` = `out/.config`) | 48b9b1e63ae445440ec471a77fca35a041882b36ed15b529541d69d23bdcf5ff |
| DTB `exynos9810-crownlte-romram-v23a-int7-shub-s2.dtb` | 9a2447f6681a0268c411a310f605dcc7c0830ac2fa729141d92d225945757a6e |
| ramdisk `rom-ram/build-33/diagnostic-initramfs.cpio.gz` (ca375b9) | 864823d34cbec8e0b7d2da06b5744bb77fb92c01eb613687c90c13c3309e3162 |
| build-33 manifest.txt / efs-ro list / shub-pins | 31177ce4... / 1e6189e5... / 583e53a0... |
| loader (shim bbea959) | fca5f05d616661c2aa9fb3a5e530309294f4842468c5d13dad74f6369582c8ee |
| `rom-ram/pack-romram-shub-s2/recovery.img` | c90e787ddde0ff041fe31c211e853fe4d5d9988303103d12da4f759d5ce02970 |
| `pack-romram-shub-s2/manifest.json` | 04f44e300d8da8bba063224501981cacfab2fe9b516d341462049dac63f9a765 |

Pack: `/mnt/ssd/shub/pack-s2.sh` (`KO=/mnt/ssd/shub/out`, the S2 DTB, `SHIM=bbea9590b`,
`RAMDISK=rom-ram/build-33/...`, parent a8198be0, restore RECOVERY 8763860c). Ramdisk:
`rom-ram/build-33/BUILD-CMD.txt` (`ADB=1 ADB_ROOT=1 ADB_PUBKEY=... EFS_RO_DIR=/mnt/ssd/shub/efs-ro-s2
SHUB_S2=1`). The EFS_RO dir (`/mnt/ssd/shub/efs-ro-s2`, mode 0700) holds the build-32 BT/Wi-Fi files
plus 19 FactoryApp files taken from `EFS.img` 20261105-215828 (add9ce72...), which was mounted
read-only and then deleted. **The ramdisk and recovery.img contain device data (MACs, sensor
calibration): mode 0600, never publish.**

Build: `make O=/mnt/ssd/shub/out ARCH=arm64 LLVM=-18 Image`; 0 warnings outside bcmdhd. W=1 is
clean for every new or changed object (`drivers/sensorhub/brcm/**`, `drivers/gps/sec_gps_bcm47531.o`,
`drivers/iio/industrialio-buffer.o`). The DTB adds no dtc warning over S1, the S1 DTB still
rebuilds byte for byte (8dd5a0de), and the decompiled S1 -> S2 diff is only the nodes named in
the DTS commit. The ramdisk host test passes (manifest positive/negative, efs-ro 21 files
positive, wrong-sha negative).

## 6. Expected PASS

Serial / `dmesg` (boot), in this order:

```
ACPM-MFD: write policy sealed: ... shub_rail=1 ...
crownlte-gps-bcm47531 gps: GPS_PWR_EN driven 0 (standby); /sys/class/sec/gps/GPS_PWR_EN/value writable through the in-kernel claimant only
spi20.0: shub s2: bus ok: sw_conf=0x2 usi_con=0x0, spi mode 3, 25000000 Hz
[SSPBBD]: Probe OK. irq=<n>, priv=...
[SSPBBD] bbd: patch sha256 ok (5568dff0...0537, 851283 bytes; AsicVersion 0x004775B0, bcm_sensorhub_a1 at 0x00800161, RAM only)
BBD:bbd_init(<major>,1) registered /dev/bbd_sensor      (,2 bbd_control, ,3 bbd_patch)
spi20.0: shub s2: mcu_power -> LDO37 via ACPM exact-rail policy (allowed; L37CTRL=0x2c), GPS_PWR_EN claimed (...)
spi20.0: shub s2: efs_cal: write-once import of the /efs/FactoryApp sensor calibration (...)
[SSPBBD] AP SLEEP driven 1
[SSP] shub s2: iio accelerometer_sensor  record 14 bytes (4.9 table 14) ok      (26 lines, all "ok")
[SENSOR CORE] ssp_sensor: 8 attributes, 7 factory/test attributes not created (S2 policy)
[SSP_IRQ]: SHUB_INT irq not used in S2 (no HIFI timestamp IRQ)
[SSP]: ssp_probe - probe success!
crownlte-romram: shub pin /vendor/bin/hw/lhd 318024 bytes sha256 b31c1080...: ok
crownlte-romram: shub pin /vendor/etc/sensor/lhd.conf 1263 bytes sha256 19a120f1...: ok
crownlte-romram: efs-ro: 21 files, sha ok
[SSP] shub s2: efs_cal/gyro_cal_data imported: 25 bytes (...)
[SSP] shub s2: efs_cal/baro_delta imported: 1 bytes (...)
crownlte-romram: efs-ro: kernel cal fed 2 of 2, import sealed (errno=0)
[SSP] shub s2: efs_cal sealed (writer): 2 of 4 calibration files imported, no further imports
```

When lhd starts (Android class main), the 4.9 sequence (LOG49 753-1604) appears:

```
[SSP] set_mcu_power: enable vdd_mcu_1p8(0), is enabled 0 (LDO37 via ACPM exact-rail: L37CTRL=0x2c, GPS_PWR_EN=0, ret 0)
ACPM-MFD: shub rail update reg=0x6e val=0xc0 mask=0xc0 0x6e 0x2c -> 0xec ...: 0
[SSP] set_mcu_power: enable vdd_mcu_1p8(1), is enabled 1 (... L37CTRL=0xec ...)
crownlte-gps-bcm47531 gps: GPS_PWR_EN := 1 (userspace, via claimant shub-s2)
bcm_spi_open++ ... [SSPBBD]: SPI @ 12000: Full Duplex Strm mode, 2B Len, with FC, Frame Len 8192 : tx ctrl 58, rx ctrl 70
[SSPBBD]: REG HSI_CTRL  @ : ...          (4 lines, as S1)
bbd_control : BBD:PassThru=1 / [SSPBBD] PatchTimer Start
bbd_common_open++ bbd_patch
bbd_control : BBD:PassThru=0 / [SSPBBD] Patch Done Timer Off / bbd_control : ESW:READY
[SSPBBD] Sensors of MCU are ready!
[SSP] MCU device ID = 85, reading ID = 85
[SSP] MCU Firm Rev : New = 19121600
[SSP] Set gyro cal data (imported) / [SSP] Set accel cal data (zero)
[SSP] initialize_light_colorid - finished: in-kernel predefine table version 180509 (...)
[SSP] batch <n>: delay ..., timeout ..., flag ..., ret ...        (HAL activity)
... 150 s:
[SSP] shub s2: report: iio devices 26 (static mismatch 0), buffers used N (bytes_per_datum mismatch 0)
[SSP] shub s2: report: hub state up, fw 19121600, resets 0, timeouts 0, ...
[SSP] shub s2: report: mcu_power 1, GPS_PWR_EN 1
```

The patch download must finish inside the 10 s LHD-killer window (4.9 needed ~1.0 s).

Over adb (read-only; ROM-RAM adb over NCM):

```
adb shell dmesg | grep -E "shub s2|SSPBBD|\[SSP\]|bbd|ACPM-MFD: shub|GPS_PWR_EN|SENSOR CORE"
adb shell getprop init.svc.lhd                         # running
adb shell ls -l /dev/ttyBCM /dev/bbd_sensor /dev/bbd_control /dev/bbd_patch /dev/ssp_sensorhub /dev/batch_io
adb shell ls /dev/ssp_data_injection                   # No such file or directory
adb shell cat /sys/class/sensors/ssp_sensor/mcu_rev    # BR0119121600,BR0119121600
adb shell cat /sys/class/sensors/ssp_sensor/sensor_state
adb shell cat /sys/class/sec/sensorhub/mcu_power /sys/class/sec/gps/GPS_PWR_EN/value   # 1 1
adb shell cat /sys/bus/spi/devices/spi20.0/efs_cal/status   # names/sizes only, sealed 1
adb shell 'for d in /sys/bus/iio/devices/iio:device*; do echo $(cat $d/name) $(cat $d/buffer/enable); done'
adb shell dumpsys sensorservice
```

PASS:
- `dumpsys sensorservice` lists the hub sensors: LSM6DSL accelerometer and gyroscope, AK09918
  magnetometer, LPS22H barometer, TMD4906 light and proximity, plus the fused ones (rotation
  vector, game rotation, step counter/detector, significant motion, tilt, pickup).
- With an app or `dumpsys` showing active connections, the recent events show live data: accelerometer
  |a| ~ 9.8 m/s^2 at rest, light changes when the sensor is covered, proximity near/far.
- `mcu_rev` = `BR0119121600,BR0119121600`.
- No `SSI frame refused`, no `hub reset request`, no WARN or BUG, and no `bytes_per_datum mismatch`.

**Never** read `/sys/class/sensors/ssp_sensor/mcu_reset` (on 4.9 a read resets the hub). It does not
exist in S2, and the allowlist keeps it that way. Do not `cat` whole directories.

Expected noise: `sensors.grip.so` and `sensors.bio.so` find no device (other drivers); logcat errors
from the HAL for factory attributes that S2 does not create; the vendor rc `chown` of absent
`ssp_sensor/*` files fails; `/efs` chown/restorecon fails with EROFS (as build-32); SELinux denials
are not enforced (ROM-RAM is permissive).

## 7. Failure signatures

| Log | Meaning | State |
|---|---|---|
| no `bus ok`, `shub s2: bus check failed` | USI/SPI not configured | no bus access, no ttyBCM; sensors off |
| no `[SSPBBD]: Probe OK` and no S2 lines | probe still deferred: gps driver or ACPM policy missing | nothing powered |
| `patch hash mismatch, refusing` / `patch header lacks` | G2 | no `/dev/bbd_patch`; lhd cannot load the hub; sensors off |
| `crownlte-romram: shub pin ... MISMATCH`, stage `shub-pins` | G6: vendor image differs | ROM stage stops (deadline restart), lhd never runs |
| `mcu_power ... refused: LDO37 policy or GPS_PWR_EN claim` | DT/policy | rail stays off; lhd fails |
| `shub rail val 0xc0 refused: LDO37 on-request limit reached` | 5th power-on this boot (lhd restarted 4 times) | intended stop; reboot clears it |
| `GPS_PWR_EN := 1 (userspace) refused` | lhd raised nSTANDBY with LDO37 off | chip stays in standby |
| `PatchTimer Start` without `Patch Done` within 10 s, then `bbd: reset request ... lhd timer` | download too slow or stuck (6.12 PIO at 25 MHz) | lhd killed and restarted, at most 3 times |
| `SSI frame refused by the S2 allowlist` + WARN | a code path built a non-allowlisted frame (bug) | frame not sent |
| `bcm_ssi_tx @ FC Bwritten ... Fail` | flow-control retries (also seen on 4.9, LOG49 1334) | harmless unless persistent |
| `MCU_REQ_RESP timeout` / `completion is timeout` | hub not answering | debug timer resets the hub, at most 3 times |
| `hub reset request refused: limit 3 reached` | M2 | hub stays down until reboot |
| `iio ... MISMATCH` or `bytes_per_datum ... !=` | IIO layout differs from 4.9 | HAL reads garbage or nothing |
| `instruction 0x.. refused (S2 allowlist)` | the HAL sent a non-library command to `/dev/ssp_sensorhub` | that context feature is off; note the value for review |
| `efs-ro: kernel cal: ... missing` / `REFUSED` | hub driver absent or the slot was rejected | uncalibrated (gyro/mag/baro offsets 0) |
| SError/panic at boot | CHUB access fault (unlikely: S1 passed) | `panic=30` -> reboot to 4.9 |

## 8. Recovery

S2 is a standard ROM-RAM trial: RECOVERY only, BOOT stays 4.9. Nothing in S2 writes storage, `/efs`,
the hub's (non-existent) flash, or any PMIC register other than L37CTRL bits 7:6. Its only lasting
effects are RAM, GPIO levels, the LDO37 enable bit and the volatile patch in chip RAM.

- Normal: the trial ends with the DONE restart. The SoC reset and 4.9's own boot sequence (lhd:
  `mcu_power` 0 then 1, then a fresh patch download) bring the hub back to the 4.9 state.
- LDO37 left on at reboot: this is the 4.9 operating state while lhd runs; 4.9 lhd switches it off
  and on at start.
- Hub stuck: bounded (3 kernel resets, 4 LDO37 "on", lhd's 3). Sensors stay off until reboot.
- Kernel hang: CL0 watchdog (30 s) or `panic=30`. Stuck with no reset: hold Power + Volume Down
  for ~10 s; if the phone loops into RECOVERY, use Odin with bright-recovery.tar (RUN-SHEET).
- C2 is not armed (as S1): a failed trial cannot leave the quarantine record UNCLEAN and spends no
  trial token.
- After return: save the serial log, read `/sys/fs/pstore/pmsg-ramoops-0`, restore bright RECOVERY
  (8763860c) and wait for `boot=booted` before the next reboot.

## 9. Not in S2 (S3)

SHUB_INT IRQ and HIFI batching timestamps (gpa4 muxed EINT); the HOST_REQ EINT wake-mask register
(suspend wake by the hub); battery overheat notify; haptic motor callback; barcode emulator
(MOBEAM); thermistor sysfs; GNSS testing; a passive check that `sensors.grip`/`bio` tolerate zero
sensors.

## 10. Risks

- R1: the first stream-mode SSI on 6.12. Frames of up to 8 KB go through IRQ-driven PIO at 25 MHz
  (S1 sent at most 12 bytes per frame). A slow patch download hits the 10 s LHD killer (bounded).
- R2: the IIO compat hunk is untested on hardware. The kernel checks every record size statically
  and logs `bytes_per_datum` of the buffers in use at 150 s.
- R3: the first HOST_REQ IRQ (gpa1-7 alive EINT, level high) on 6.12.
- R4: the attribute and `/dev/ssp_sensorhub` allowlists may block something the HAL wants. Both log
  every refusal, so a follow-up can widen them deliberately.
- R5: calibration formats are taken from the 4.9 loaders (gyro 3 x s32 + 13-byte AKM block, baro as
  decimal text). The values are not logged, so checking them on hardware means comparing sensor
  output.
- R6: suspend while sensors run: the AP_SLEEP pulse works, but there is no HOST_REQ wake (S3).
  Missed events can cause timeouts and then (bounded) resets.
- R7: gpsd can start GNSS through lhd on a location request (no kernel write beyond section 3).
- R8: not reviewed (no Sol loop yet) and not run on hardware.
