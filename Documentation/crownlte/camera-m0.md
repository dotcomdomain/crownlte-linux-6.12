# crownlte camera M0: sysfs-only camera stub

Branch `crownlte-camstub-opus` from int17 `69f4e2d05`, worktree `/mnt/ssd/camstub-opus` on gekko, build
directory `/mnt/ssd/camstub-opus-out`, logs and scratch in `/mnt/ssd/camstub-opus-tools`. **Build only;
nothing here has run on the phone.** Milestone M0 of `camera-research-2026-11-19.md` (section 5).

## 1. What and why

On 6.12 `vendor.camera.provider` (the 32-bit Samsung HAL `libexynoscamera3.so` behind Lineage's AIDL
provider `android.hardware.camera.provider-service_32.samsung`) crashes about every 5 s. The HAL reports 3
cameras. For camera 0 it reads `/sys/class/camera/rear/rear_sensorid`; the file does not exist, so
`getCameraInfo` fails (`Camera info query failed!`), the provider clears its module and then dereferences
it in `notifyDeviceStateChange` (SIGSEGV, fault address 0x8). init restarts it. That costs CPU, log space
and battery on a daily driver.

`drivers/misc/crownlte-camera-sysfs.c` (`CONFIG_CROWNLTE_CAMERA_SYSFS`, default n, `=y` in
`crownlte-int14.config`) creates the class `camera` with four devices, `rear`, `front`, `secure` and
`flash`, each **without a parent**. They therefore appear as `/sys/devices/virtual/camera/<dev>`, which the
vendor policy labels `sysfs_camera` (`vendor_file_contexts`: `/sys/devices/virtual/camera(/.*)`), and as
`/sys/class/camera/<dev>` links. The files carry the sensor IDs from the device tree and fixed values
taken from the 4.9 driver. With them the HAL can build its static camera info, the provider should stay
up, and cameraserver should list the cameras. Opening a camera still fails (no V4L2 nodes); that is
expected for M0.

**Nothing touches hardware.** The driver has no register, I2C/SPI, GPIO, regulator, clock, pinctrl, MMIO
or SMC access, loads no firmware and does no file I/O. Its only inputs are four DT integers and sysfs
writes, which are validated and discarded. No owner gate is involved (G-CAMPMIC, G-FLASH and G-IRIS-LED
stay closed).

The driver binds only to a `samsung,crownlte-camera-sysfs` DT node (binding
`Documentation/devicetree/bindings/misc/samsung,crownlte-camera-sysfs.yaml`). The probe refuses any
device without an OF node or without that compatible, so a platform device that matches by driver name
(for example one with software-node properties) gets nothing; the IDs are read with
`of_property_read_u32` only. A DTB without the node gets nothing: no class, no files (as today).

## 2. Files

All files are attribute groups of their class device, so they exist before the `KOBJ_ADD` uevent that
makes ueventd run `restorecon` on the device directory. The devices have no `dev_t` (no `dev` file, no
`/dev` node). "Owner" is the owner after the vendor `init.samsungexynos9810.rc` `on post-fs-data` chown
lines (which change owners only, not modes); "root" means no chown line.

<!-- camera-m0-files begin -->
| Device | File | Mode | Content | Owner | Read/written by (HAL) | 4.9 source |
|---|---|---|---|---|---|---|
| rear | `rear_sensorid` | `0444` | `"36\n"` | cameraserver | `getSensorIdFromFile(0)` from `constructStaticInfo` (getCameraInfo, camera 0) | `fimc-is-sysfs.c:210-233`, DT `rear_sensor_id` |
| rear | `rear2_sensorid` | `0444` | `"33\n"` | root | `getSensorIdFromFile(2)` (camera 2, tele) | `:1223-1234,3095`, DT `rear_second_sensor_id` |
| rear | `rear_camfw` | `0444` | `"NULL NG_FWCDFW1CD1CD4\n"` | system:radio | `getSensorFWFromFile(0)` (EXIF, ImageUniqueId), `m_readRomThreadFunc` (camera open) | `:787-868,3068` |
| rear | `rear2_camfw` | `0444` | `"NULL NG_FWCDFW1CD1CD4\n"` | system:radio | `getSensorFWFromFile(2)` (EXIF) | `:1236-1254,3085` |
| rear | `ssrm_camera_info` | `0644` | `""` | cameraserver | written by `storeSsrmCameraInfo` (stream start/stop) | `:235-332` |
| front | `front_sensorid` | `0444` | `"31\n"` | cameraserver | `getSensorIdFromFile(1)` (camera 1) | `:186-208,232`, DT `front_sensor_id` |
| front | `front_camfw` | `0444` | `"NULL NG_CD3\n"` | system:radio | `getSensorFWFromFile(1)`, `m_readRomThreadFunc` | `:409-456,745` |
| secure | `secure_sensorid` | `0444` | `"306\n"` | root | `getSensorIdFromFile(10)` (iris camera id 10, only when used) | `:335-348`, DT `secure_sensor_id` |
| flash | `rear_flash` | `0664` | `"15\n"` | cameraserver:system | written by `control_torch_flash` (torch) and `HAL3_camera_device_open` (torch off) in `camera.exynos9810.so` | `leds-s2mpb02.c:428-515,613-623,718` |
<!-- camera-m0-files end -->

Modes are the 4.9 modes (`S_IRUGO` = 0444, `ssrm_camera_info` 0644, `rear_flash`
`S_IRUSR|S_IWUSR|S_IRGRP|S_IWGRP|S_IROTH` = 0664). The 4.9 `rear_camfw` and `rear2_camfw` also had a store
function, but with mode 0444 (only root could reach it, and it did nothing useful); M0 has no store there.

### 2.1 Write behaviour

- **`flash/rear_flash`:** `"0"` (torch off, optionally with `\n`) returns the byte count: the torch is off,
  so the request is true. Any other unsigned number (1 = torch on, 100/200 = factory torch/flash,
  1001-1010 torch levels, 2000-2015 torch currents, anything else) returns **-EOPNOTSUPP**: M0 has no
  torch. A value that is not an unsigned decimal number returns -EINVAL (4.9 returned -1 = -EPERM there).
  No value reaches hardware; M1 will drive the S2MPB02 torch behind this file.
- **`rear/ssrm_camera_info`:** every write is accepted (returns the byte count) and discarded; a read is
  empty. 4.9 kept a table for Samsung's SSRM power manager; Lineage has no SSRM, and the HAL only writes.
- Each attribute logs its **first read** once per boot (per bound instance), e.g.
  `crownlte-camera-sysfs: first read rear/rear_sensorid by <comm>[<pid>]: "36\n"`. Later reads are
  silent; writes are never logged (the HAL already logs its torch writes with path and strength,
  `flashFilePath(%s) strenght(%d)`, and `ssrm_camera_info` is only written once a camera streams). The
  one print function counts the lines it prints (`log_lines`), so KUnit checks the number of printed
  lines, not only the guard state. Probe logs one line:
  `M0 sysfs stub: rear 36, front 31, rear2 33, secure 306; no hardware access, torch unsupported`.

### 2.1a `rear_flash` read value: "15\n" (trade-off)

4.9 `s2mpb02_show` returns `S2MPB02_TORCH_OUT_I_MAX - 1` = 15, the highest torch current step of the
S2MPB02. M0 keeps "15\n" for 4.9 parity, although every torch-on write fails, so the file then reports
a capability that M0 does not deliver. Why that is acceptable: **nothing on the phone reads this file.**
In the vendor image only `init.samsungexynos9810.rc` (chown), `vendor_file_contexts` (label) and the two
`camera.exynos9810.so` copies (`lib/hw` and `lib64/hw`) contain the path. In the HAL the two users,
`control_torch_flash` and `HAL3_camera_device_open`, open it with `fopen(path, "w+")` and only write
(`fwrite`, `fflush`, `fclose`); `libexynoscamera3.so` and the provider binary do not name it, and
`SYSTEM.img` (ext4, searched raw; compressed APK/JAR entries not covered) has no `rear_flash` string. So
no torch step count is derived from this file: `control_torch_flash(type, on, level)` writes `"0"` for
off, `"1001"`, `"1002"`, `"1004"`, `"1006"`, `"1009"` for levels 1-5 and `"1"` otherwise, with the
level coming from its caller, never from a read. The alternative, "0\n",
would match M0's behaviour but differ from 4.9 for a reader that does not exist, and M1 makes "15" true
again. First-run check: section 7 item 6 (`cat` gives `15`; no `first read flash/rear_flash` line
during normal use means nothing read it).

### 2.2 Files and devices left out

<!-- camera-m0-absent begin -->
| Device | File | Why it is absent in M0 |
|---|---|---|
| rear | `fw_update` | Read by `camera.exynos9810.so` `init_func`. On 4.9 the read ran the ISP/ROM hardware init and returned `HW init done.`; M0 cannot do that. A missing file is tolerated: the provider logs `module init file open fail` and continues (trial capture, section 3 of the research report). |
| rear | `rear_awb_master` | Read by `getAWBCalibrationGain` inside `constructStaticInfo`. Missing file: the gains stay at the HAL default 0x400 (unity) and a DEBUG line `getAWBCalibrationGain: failed to open sysfs entry` is logged. The 4.9 content is calibration data from the module F-ROM, which M0 cannot read; fake data would skew colours later. |
| rear | `rear_awb_module` | As `rear_awb_master` (same function). |
| rear | `rear_sensorid_exif` | Read only by `m_setExifChangedAttribute` (capture). 4.9 content comes from the F-ROM. |
| rear | `rear2_sensorid_exif` | As `rear_sensorid_exif`. |
| rear | `rear_mtf_exif` | Read only by `getMTFdataEXIFFromFile` (capture); F-ROM data. |
| rear | `rear_mtf2_exif` | As `rear_mtf_exif`. |
| rear | `rear2_mtf_exif` | As `rear_mtf_exif`. |
| rear | `rear3_sensorid` | Named in the HAL, but did not exist on 4.9 crownlte (no third rear camera). Creating it could make the HAL expect one. |
| rear | `rear3_camfw` | As `rear3_sensorid`. |
| front | `front_sensorid_exif` | Read only at capture; 4.9 content from the front EEPROM. |
| front | `front_mtf_exif` | As `front_sensorid_exif`. |
| front | `front2_sensorid` | Named in the HAL, but no second front camera; not on 4.9. |
| front | `front2_camfw` | As `front2_sensorid`. |
| flash | `rear_flash2` | Not on 4.9 crownlte (`CONFIG_LEDS_S2MPB02_MULTI_TORCH_REAR2` off). `control_torch_flash` only opens it for a flash type this device does not report. |
| flash | `rear_flash3` | Not on 4.9; as `rear_flash2`. |
| flash | `front_flash` | Not on 4.9 (no front flash LED). |
| flash | `irled_torch` | 4.9 only with `CONFIG_LEDS_IRIS_IRLED_CERTIFICATE_SUPPORT` (off); IR LED is owner gate G-IRIS-LED. |
<!-- camera-m0-absent end -->

**No `ois` device.** The only `ois` file the HAL names is `ois/ois_exif`, read by `getOisEXIFFromFile` from
`m_setExifChangedAttribute`, i.e. at capture time, never while the provider starts. Its 4.9 content
(`camera_ois_exif_show`) is the OIS MCU firmware version and error status, which come from the OIS
hardware. The other 4.9 `ois` files (`selftest`, `ois_power`, `autotest`, `autotest_2nd`, `ois_rawdata`,
`oisfw`, `ois_diff`) are factory tools that power the OIS and are not named by the HAL. So the device would
only carry invented data. The vendor init `chown` lines for `ois/*` then fail as they do today.

Also left out: the factory/service files of 4.9 that the HAL never names (`*_camfw_full`, `*_checkfw_*`,
`*_camtype`, `*_moduleid`, `*_afcal`, `*_caminfo`, `*_hwparam`, `rear_calcheck`, `rear_sensor_standby`,
`rear_dualcal*`, `rear2_tilt`, `rear_paf_*`, `rear_f2_*`, `rear_camfw_all`, `front_mipi_clock`, `iris_*`,
and `/sys/devices/svc/Camera/*`). Their `chown` lines fail as today (a log line each, no other effect).

## 3. Evidence

From the vendor image (`backups-20261103/partitions/VENDOR.img`, read with `debugfs -c`; copies and
disassembly in `/mnt/ssd/camstub-opus-tools/vendor`, scripts `xref.py`, `xref2.py`, `whois.py`,
`annot.py` there; thumb code, symbols from `.dynsym` and `.gnu_debugdata`):

- **Sensor IDs.** `getSensorId(int)` reads `getSensorIdFromFile(camId)` for camId 0, 1, 2 and 10 and
  caches the result. `getSensorIdFromFile` takes the path from a table (`0x175ec8`: rear, front, rear2,
  front2, rear3, five times rear, secure), `fopen("r")`, `fgets(50)`, `atoi`. A missing file returns -1
  (`failed to open sysfs entry`) and leads to `Unknown sensor` and the crash. **A value of 0 makes
  `getSensorId` call the assert path** (`camId(%d):sensorId == SENSOR_NAME_NOTHING, assert!!!!`, an abort).
  So the driver refuses 0 (and values above `INT_MAX`, which `"%d"` would print negative): the probe then
  fails and creates nothing. `"%d\n"` is the 4.9 format (`fimc-is-sysfs.c:229`). The HAL has sensor
  classes for SAK2L3 (36), S5K3H1 (31), S5K3M3 (33) and S5K5F1 (306), the 4.9 enum values
  (`exynos-fimc-is-sensor.h:93-135`) and the 4.9 DT values (`exynos9810-crownlte_eur_open_26.dts:11128-11131`).
- **What runs during getCameraInfo.** `constructStaticInfo` calls `getSensorId` and
  `getAWBCalibrationGain` (`rear_awb_master`/`rear_awb_module`, defaults to 0x400 when missing). Nothing
  else under `/sys/class/camera` is read before a camera is opened: `*_camfw` is read by
  `getSensorFWFromFile` (called from `getImageUniqueId` and `m_setExifChangedAttribute`) and by
  `m_readRomThreadFunc` (camera open); the `*_exif` files only by the EXIF code; `ssrm_camera_info` is
  written from `start/stopPipes` and `sensorStandby`.
- **`*_camfw` value.** Both readers `fopen("r")` and `fgets` the string (25 bytes in
  `getSensorFWFromFile`) and only log it or copy it into EXIF; a missing file is also tolerated (error log).
  M0 returns exactly what the 4.9 driver returns when the module ROM version is not valid
  (`"NULL NG_FWCDFW1CD1CD4\n"` for rear/rear2 with `CAMERA_REAR2`, `"NULL NG_CD3\n"` for front with
  `CONFIG_CAMERA_EEPROM_SUPPORT_FRONT`). That is a real 4.9 output, it states truthfully that no ROM was
  read, and it fits the 25-byte buffer. No invented version string.
- **Torch.** `camera.exynos9810.so` `control_torch_flash` opens `flash/rear_flash` (or `front_flash`,
  `rear_flash2`, `rear_flash3` by flash type) with stdio (`"w+"`), writes `"0"` (off) or
  `"1"`/`"1001"`..`"1009"`,
  `fflush`, `fclose`; it returns `fclose()`'s result (EOF on a failed write) or -ENOSYS when `fopen`
  fails. Its only caller, `set_torch_mode_common_internal`, **ignores that return value**: it stores the
  new state, calls the framework's `torch_mode_status_change` callback and returns success either way.
  So the kernel error code never reaches cameraserver; it only produces the HAL's own
  `control_torch_flash` error line in logcat. Choosing -EOPNOTSUPP
  over silent success makes a torch-on attempt visible in the logs; choosing it over -EIO says "not
  implemented" rather than "hardware failed". The provider's `Module 2.4 device must support set torch
  API!` check is about the HAL's function table, not the file. Before a camera open,
  `HAL3_camera_device_open` writes `"0"` to `rear_flash` (opened `"w+"`) if the torch was on; that must
  and does succeed.
- **SELinux.** `vendor_sepolicy.cil` allows `hal_camera_default` read on `sysfs_camera` and read/write on
  `sysfs_camera_writable`; `vendor_file_contexts` labels `/sys/devices/virtual/camera/flash/rear_flash`
  and `/sys/devices/virtual/camera/rear/ssrm_camera_info` `sysfs_camera_writable`. The provider runs as
  `cameraserver`; the files it writes are chowned to it (`rear_flash` cameraserver:system 0664,
  `ssrm_camera_info` cameraserver 0644).

## 4. Device tree

`arch/arm64/boot/dts/exynos/exynos9810-crownlte-camera-m0.dtsi` adds `/camera-sysfs`:

```
camera-sysfs {
	compatible = "samsung,crownlte-camera-sysfs";
	samsung,rear-sensor-id = <36>;
	samsung,front-sensor-id = <31>;
	samsung,rear2-sensor-id = <33>;
	samsung,secure-sensor-id = <306>;
};
```

The compatible follows the repo's `samsung,crownlte-*` convention (`samsung` is a registered vendor
prefix, `crownlte` is not). The YAML binding requires all four IDs as uint32 in 1..2147483647 and allows
no other property.

It is included by the daily DTS and the four int16 trial DTS files that int17 lists (integration-17.md
section 5), before `int16-fw-path.dtsi` in the trial files. No other DTS includes these five files.
Built with `build-dtb.sh` (`KSRC=/mnt/ssd/camstub-opus`, `KO=/mnt/ssd/camstub-opus-out`):

| DTB | old sha256 (= int17) | new sha256 |
|---|---|---|
| `exynos9810-crownlte-int14` (daily) | `40b0a1432365ae9a797255d87f365f51d0a02cdf98ce9f4a11a67aabac2dcc23` | `41f262cd5b7b565c8eaaeec6691f38f972fe5a28781d3e8eb10f2c2d5b8dcb0e` |
| `romram-v23a-int16-sleepu` | `09d59e45e192a3a19785983a8973ef1400df29e8f57883511118f551697c605e` | `ef42defa252f066d6243704b0f2267748eca8588fa6e6a3846b465ea6e78db85` |
| `romram-v23a-int16-chg` | `7a1341a2470fa29a613db15a7b7dcf0d6c672387d20bcbe8368477d815f4fd9c` | `e9666317ca21b5a7ee3b3039230ff18f44615d4e7eb081774327caeda1631edb` |
| `romram-v23a-int16-gates` | `e4a185d515611d0c68e15994a27712f3f438c0f8c96fd09e2cb0c4496d9bdbab` | `1915f467377ba6f5b277819d16d7d33b7c28e427ec474a48beed2e7def72563c` |
| `romram-v23a-int16-poweroff` | `0648f88eea21020371498b2222a22f006109d2049c54dda0ecbeaf341e883e5e` | `d35230b01c7d4036c7fc667340efc176ccf11a2223a8b51ae751498722d68dd0` |
| `romram-v23a-int16-mm0a` | `3aeba28fa6e2299dd018d5da1504c4490723ac9564c6ea8d24a3e70c85780491` | unchanged |
| `romram-v23a-int16-mm0a-ref` | `227286c65305eb3864ecc4c1f55a3dc4e2428da614b1023fadb94bec29ac3e27` | unchanged |

- The old column was rebuilt from this branch before the DT commit and equals int17's table. (The
  hashes of the first camera round, with the `crownlte,` names, are superseded.)
- `dtc -I dtb -O dts` old vs new: the only difference in each changed DTB is the `camera-sysfs` node
  (values `0x24 0x1f 0x21 0x132`). The 33 dtc warnings are unchanged in count and text.
- Older trial DTBs (int14, int15 and earlier) are not changed; they are not built for int17 packs.

**Why the MM0a DTBs stay unchanged.** `romram-v23a-int16-mm0a` and `-mm0a-ref` are not the DTBs of an
MM0a trial from this branch: an MM0a trial is packed from `crownlte-mm0a-pack`, whose pack check
compares these DTBs byte for byte with the committed `tools/testing/crownlte/mm0a-fixtures`. Adding the
camera node here would break that comparison without helping any trial. Without the node an MM0a trial
keeps the provider crash loop it has always had; that is pre-existing, not a regression from this
branch, and it does not affect the PMU survey. When MM0a merges forward (or the next integration makes a
new MM0a pack), include `exynos9810-crownlte-camera-m0.dtsi` in both MM0a DTS files in that pack branch,
regenerate the fixtures there, and add both names to `WITH` in `camera-m0-check.py`.

**Validation against the binding.** `make dt_binding_check
DT_SCHEMA_FILES=misc/samsung,crownlte-camera-sysfs.yaml` passes (dtschema 2026.9 and yamllint in a venv
under `/mnt/ssd/camstub-opus-tools/venv-dtschema`; gekko has neither installed, and no system package
was installed). `dt-validate` with the processed schema on the five changed DTBs reports nothing for
`/camera-sysfs`; the other messages (828 for the daily DTB) are pre-existing vendor nodes and identical
for the old and new daily DTB. Negative check: the same DTB with `samsung,secure-sensor-id = <0>`, or
with an extra property and a missing ID, is rejected by the schema (`0 is less than the minimum of 1`,
`'samsung,bogus' does not match`, `'samsung,front-sensor-id' is a required property`).

## 5. Config

`CONFIG_CROWNLTE_CAMERA_SYSFS` depends on `OF && SYSFS` and on `ARCH_EXYNOS || COMPILE_TEST`.
`crownlte-int14.config` gains `CONFIG_CROWNLTE_CAMERA_SYSFS=y` at the position olddefconfig puts it, so
the committed file is again identical to its olddefconfig output (rechecked after the dependency change:
byte-identical; `savedefconfig` puts the line right after `CONFIG_CROWNLTE_S2DOS05_DIAG=y`, the same
order). `CONFIG_CROWNLTE_CAMERA_SYSFS_KUNIT_TEST` depends on `KUNIT=y` and does not appear (KUnit is off
on the phone). The KUnit config sets `COMPILE_TEST=y` (UML has no `ARCH_EXYNOS`; kunit.py's UML config
enables virtio PCI, which provides the `HAS_IOMEM` that `COMPILE_TEST` needs).

## 6. Build and tests

Logs in `/mnt/ssd/camstub-opus-tools`.

**Build** (`make -j4 O=/mnt/ssd/camstub-opus-out ARCH=arm64 LLVM=-18`, clang/LLD 18, the output
directory copied from `int17-out`):
- Baseline (this tree before any change, `build-base.log`): rc 0, a full recompile because the source
  path differs from int17's; 73 warnings, the same set as int17's `build.log` (all vendor bcmdhd); Image
  35,725,320 bytes as int17.
- With `CONFIG_CROWNLTE_CAMERA_SYSFS=y` (first round `build-m0b.log`, fix round 1 `build-r1.log`):
  rc 0, the fix round compiles only `drivers/misc/crownlte-camera-sysfs.o` and the version stamp,
  **0 new warnings**. A re-make compiles nothing; the build leaves `.config` equal to the committed config.
- `W=1` on `drivers/misc/crownlte-camera-sysfs.o` (`w1-r1.log`): 0 warnings; the object was then rebuilt
  with normal flags. (`W=12` stops in core headers, `local_lock.h` `-Wshadow` and `asm-offsets.c`
  `-Wunused-macros`, before reaching any driver; not from this change.)
- **Image** `3536341f675ca8a78d2fb86832b8682ce1a34beb3f97034f52a12de0a3dff2d4`, 35,725,320 bytes, header
  `image_size` 0x02390000 (both as int17: the driver did not cross a section alignment boundary);
  Image.gz `bb1023a4b91c4339d20dcbb0d15fdd0a72e2a9b4fa8a097a704ab789971ee4a4`. The hash depends on the
  link time stamp.
- Image content: IKCONFIG equals `.config`; System.map has `crownlte_cam_probe` and
  `crownlte_camera_class` and no KUnit symbol; the compatible string occurs twice (match table and the
  refusal message).
- **No hardware access, checked on the object:** its undefined symbols are only `__devm_add_action
  __platform_driver_register __stack_chk_fail _dev_err _dev_info _printk class_register
  class_unregister dev_err_probe device_create_with_groups device_unregister devm_kmalloc kstrtouint
  of_match_device of_property_read_variable_u32_array platform_driver_unregister sysfs_emit`.

**Tests:**

| Test | Command | Result |
|---|---|---|
| checkpatch (with the tree) | `scripts/checkpatch.pl --strict -f` on the driver, test, overlays, dtsi, binding, check script | 0 errors, 0 warnings, 0 checks. With the tree checkpatch also checks DT compatibles against the bindings and vendor prefixes; on the first-round driver it reports `"crownlte,camera-sysfs" appears un-documented` and `vendor "crownlte" appears un-documented`, now nothing. Per commit only process findings remain: no `Signed-off-by` (this repo's commits carry none), `Co-Authored-By` spelling (project rule), "does MAINTAINERS need updating?" |
| dt_binding_check | `make dt_binding_check DT_SCHEMA_FILES=misc/samsung,crownlte-camera-sysfs.yaml` (venv tools) | rc 0, no message for the new binding (`dt_binding_check.log`) |
| dt-validate | processed schema on the 5 changed DTBs and on 2 broken variants | section 4: nothing for `/camera-sysfs`, same messages as the old DTB; the broken variants are rejected |
| KUnit (UML, gcc) | `tools/testing/kunit/kunit.py run --kunitconfig=tools/testing/crownlte/camera-m0.kunitconfig --build_dir=/mnt/ssd/camstub-opus-tools/kunit-uml` | 12/12 pass, 0 build warnings (`kunit-r1.log`; `kunit-uml/test.log` shows the probe line, the first-read lines, the three bad-DT refusals, the software-node refusal `binds only to a samsung,crownlte-camera-sysfs DT node` and the `-EBUSY` refusal) |
| KUnit, live node | the same, booted with `--kernel_args dtb=live.dtb` (a DTB with a real `/camera-sysfs` node) | the real node binds at boot; all 12 cases **skip** (`live DT has a samsung,crownlte-camera-sysfs node`), no test overlay is applied (`kunit-live.log`) |
| KUnit mutants | `mutants.py`: `front_camfw` text, `"0"` rejected, `secure` renamed, **log call moved outside the once-guard**, **no DT gate + `device_property_read_u32`** | all 5 killed, each by the intended case (`layout`; `writes`; `layout`,`log_once`; `log_once`; `swnode_refused`), driver restored byte for byte |
| host consistency | `tools/testing/crownlte/camera-m0-check.py --selftest --dtb-dir <built DTBs>` | PASS: 9 files on 4 devices, 18 absent files and 7 built DTBs agree (driver, KUnit, overlays, doc, binding, DT); 20/20 mutations detected; the first-round DTBs fail it |
| DT | `build-dtb.sh` old/new, `dtc -I dtb -O dts` diff | section 4: only the new node, values 36/31/33/306, warnings unchanged |

The host check reads the **built** DTBs with its own flattened-tree parser and compares exact property
bytes: `/camera-sysfs` must be the only node with the compatible, with exactly `compatible` and the four
IDs as 4-byte big-endian values; the MM0a DTBs must have no such node. From each built DTB's IDs it
derives the bytes the driver prints (`"%d\n"`) and compares them, trailing newline included, with the
doc table; KUnit compares the show output with `memcmp` over the returned length.

What the tests prove: the driver creates exactly the files of section 2 under
`/devices/virtual/camera/<dev>` with no parent and no `dev_t`, with the listed modes and contents; the
store rules; that each first-read line is printed once; that a missing, zero or too large ID, a second
node, or a name-matched device without a DT node creates nothing; that the tests never touch a real
node; that the overlay removal tears everything down; that the built DTBs carry exactly the intended
bytes and match the binding; that the arm64 build is clean and calls nothing but driver-core, OF
property and sysfs functions. The KUnit run is UML on x86 with gcc, not the arm64 clang binary (that one
is only built and inspected).

What they do not prove: anything about the HAL at run time. Whether the provider stays up, which files
it reads, ueventd/`restorecon` labelling, the vendor `chown` result and SELinux access are only checked
on the phone (section 7). No qemu run: gekko has no `qemu-system-aarch64`, and I did not install
packages on the shared host.

## 7. First on-phone run (ROM-in-RAM, M0 row of the research report)

Boot a pack with this Image and a camera DTB (any changed DTB above), let Lineage run for at least as long
as a normal trial, then check:

1. **No crash loop.** `logcat -b all` for the whole run has no `Camera info query failed`, no
   `Fatal signal 11` from `vendor.camera.provider` / `android.hardware.camera.provider-service_32.samsung`,
   and `init` does not restart `vendor.camera.provider` (one start only; `getprop
   init.svc.vendor.camera.provider` = `running`, `ps -A` shows one provider PID through the run).
2. **Cameras listed.** `dumpsys media.camera` lists the provider's devices (expected 3: ids 0, 1, 2 with
   their facing) and shows no "device status NOT_PRESENT" for them.
3. **Kernel lines.** `dmesg`/the serial log has the probe line
   `crownlte-camera-sysfs camera-sysfs: M0 sysfs stub: rear 36, front 31, rear2 33, secure 306; ...` and
   `first read` lines; expected at least `rear/rear_sensorid`, `front/front_sensorid`,
   `rear/rear2_sensorid` by the provider process. Record every `first read` line: it is the list of
   files the HAL actually reads on this ROM.
4. **Files and labels.** `ls -lZ /sys/class/camera/*/` shows the nine files with the modes and owners of
   section 2 and the contexts `sysfs_camera` / `sysfs_camera_writable`; `cat` of each gives the table
   contents. No `avc: denied` for `sysfs_camera*`.
5. **HAL lines.** `ExynosCameraSensorInfo`/`getSensorId` lines show IDs 36/31/33; the remaining expected
   noise is `init_func: module init file open fail` and the DEBUG `getAWBCalibrationGain: failed to open
   sysfs entry`.
6. **`rear_flash` reads.** Before anything else touches it, check that the serial/dmesg log has **no**
   `first read flash/rear_flash` line: then nothing on this ROM reads the "15" (section 2.1a). Then
   `cat /sys/class/camera/flash/rear_flash` gives `15` (and produces that line once).
7. Optional, attended only: tap the Quick Settings flashlight. Expected: no light, the tile may show "on"
   (the HAL reports success regardless, section 3), HAL lines `flashFilePath(/sys/class/camera/flash/rear_flash)
   strenght(...)` and a `control_torch_flash` error for the failed write; tapping again writes `"0"`
   (success, no error line). No crash. Opening the Camera app is expected to fail cleanly (no V4L2
   nodes); note what the app and the provider log, and check the provider is still up afterwards.

Any `avc: denied`, a provider restart or an abort in `getSensorId` is a failure to report with logs.

## 8. Risks and open questions

- **Static info may still fail later in getCameraInfo** for a reason not visible in the capture (the
  crash happened at the first file). The disassembly shows only the AWB files as further sysfs reads in
  `constructStaticInfo`, and they are tolerated, but other non-sysfs failures cannot be excluded without a
  run. If the provider still crashes, the `first read` lines and the HAL log show how far it got.
- **Camera open attempts** (Camera app, a face-unlock or QR service) will fail in the HAL. The provider
  surviving a failed open is not proven; on 4.9 a failed open was handled, but the error path here
  (no `/dev/video*`) differs. Watch for a provider crash after an app tries a camera.
- **Torch tile shows "on" without light**: cosmetic, a direct result of the HAL ignoring the write
  result; M1 fixes it by driving the torch.
- **cameraserver may now keep the HAL loaded** and do more work at boot than with the crashing provider
  (static info for 3 cameras once). Expected cost is small; compare CPU and wakeups with the previous run.
- **Iris (`secure_sensorid` = 306)**: the HAL only reads it for camera id 10 (iris), which Lineage does
  not expose; it is there for parity with 4.9 and the requested device list.
- `ssrm_camera_info` and `rear_flash` reads return 4.9 constants (empty, `15`); nothing found in the
  vendor or (uncompressed) system image reads them. `15` advertises torch steps M0 does not have
  (section 2.1a); checked on the first run (section 7 item 6).