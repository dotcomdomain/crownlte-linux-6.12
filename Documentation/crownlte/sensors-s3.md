# crownlte sensor hub stage S3: the rest of the 4.9 hub, and EINT wake

Branch `crownlte-sensors-s3`, from `crownlte-sensors-s2` dd62dd7c2 (S2 Sol R18 APPROVE, r18 passed
on hardware). Build-only: nothing in this document has run on the phone. Pack
`rom-ram/pack-romram-shub-s3` (section 6), same ramdisk as S2 r3-r18 (build-36).

S3 adds what `sensors-s2.md` section 9 left out, plus what a daily driver needs from the hub:
- SHUB_INT (gpa4-0) and the HIFI/VDIS gyro timestamps;
- real EINT wake on 6.12: the Exynos9810 PMU EINT wake mask (0x60c) and the 4.9 filter switch,
  generic in pinctrl, so the power key, the PMIC IRQ and HOST_REQ can all wake through
  `enable_irq_wake()`;
- HOST_REQ as a working wake source (also in s2idle);
- battery overheat notify, haptic motor callback, thermistor sysfs;
- GNSS readiness and an allowlist re-check against the vendor userspace.

Everything S2 guarantees stays: the owner policy ("same as 4.9": the pinned vendor lhd launched by
the trusted setup is the boundary, TX content rules audit-only), the G1-G10 guards, sessions,
the teardown gate, the lock order. Section 5 lists the S3 additions to the lock order.

## 1. Commits

| Commit | What |
|---|---|
| f99955f03 `pinctrl: samsung: exynos9810 EINT wake mask and 4.9 filter switch` | `pinctrl-exynos.c`, `pinctrl-exynos.h`, `pinctrl-exynos-arm64.c` |
| 2f0069199 `sensorhub: S3: SHUB_INT, HOST_REQ wake, thermistor sysfs, motor callback, overheat notify` | `drivers/sensorhub/brcm/*`, `include/linux/ssp_motorcallback.h` |
| f3c7fdd41 `power: supply: max77705-ro-battery: sensor hub overheat notify` | `max77705-ro-battery.c`, `include/linux/power/max77705_ro_battery.h` |
| fc4b3258b `arm64: dts: crownlte: ROM-RAM int7 + sensor hub S3 DTB` | `exynos9810-crownlte-romram-shub-s3.dtsi`, `...-int7-shub-s3.dts` |
| f12b71adb `tools/testing: crownlte exynos9810 EINT wake/filter host test` | `tools/testing/crownlte/e9810-eint-test.sh`, 82 checks (102 since R1) |
| 240a05221 `tools/testing: crownlte ssp_enable / SHUB_INT depth interleaving model` | `tools/testing/crownlte/shub-s3-model.sh` |
| (this file) `Documentation: crownlte sensor hub S3` | |

r0 Image: fc4b3258b. r1 Image: f708f1ff2 (Sol R1 fixes 9d037c9cc, 0ffee402c, c6f3f2f93, f708f1ff2). r2 Image: 0eeae5404 (Sol R2 fixes 646369268, 0eeae5404). The doc commits add only this file.

### Sol R1 (b90c5d24f: CHANGES) and r1

| # | Finding | Fix |
|---|---|---|
| R1-S1 should | a hub thermistor refresh sent no uevent when only temperatures changed (`mx_update()`'s `changed` excludes them) | `max77705-ro-battery.c` `mx_update(m, kick=false)`: after a good sample "battery" always gets `power_supply_changed()`, "ac" when the charger NTC value or validity changed (c6f3f2f93) |
| R1-S2 nit | a good PMU write with a failed read-back skipped the restore; the failing syscore callback gets no resume, so the sleep mask stayed; resume cleared `written` before the restore was confirmed | pure `e9810_wake_install()`/`e9810_wake_restore()` (`pinctrl-exynos.c`): ownership starts right after the save, every later failure restores, ownership ends only when the restore reads back; a failed restore keeps the first saved value (the next install does not re-save) and is retried at the next syscore resume and at the ALIVE resume_early (`exynos9810_eint_wake_restore_owed()`), which also runs after an aborted sleep (9d037c9cc) |
| R1-S3 nit | an out-of-range VDIS index sample used its index + 0xffffffff marker as a 64-bit timestamp, poisoning `lastTimestamp` | `ssp_data.c get_timestamp()`: such a sample gets the current AP time (valid, monotonic, delivered in order; the 4.9 HAL takes kernel timestamps as given) (f708f1ff2) |
| R1-S4 nit | the batching reset cleared only SENSOR_MAX of the 1000 ring entries | `ssp_dev.c ssp_reset_batching_resources()`: `sizeof(data->ts_index_buffer)` under `ts_lock` (f708f1ff2) |
| R1-S5 nit | the syscore ops and the global pointer outlived the devm state if the pinctrl probe failed later | `exynos9810_eint_wake_arm()`: `devm_add_action_or_reset(exynos9810_eint_wake_release)` right after `register_syscore_ops()`; the action (run before the earlier devm allocation is freed) unregisters the ops and unpublishes the state (9d037c9cc) |
| R1-S6 nit | EINT_MASK was written when only the property was present, before the offset, PMU and S1c checks | `exynos9810_eint_wake_prepare()` runs before the bank loop and decides through the pure `e9810_arm_refusal()` (property, exact 0x60c, S1c, second claim, PMU regmap); masking happens only for an accepted arming and still before the chained parents; a refusal writes no register (`not armed, nothing written: <reason>`) (9d037c9cc) |
| R1-S7 nit | the 1 s limit measured scheduled deadlines; a late worker let a second refresh run at once | the worker claims its slot when it actually runs (`notify_next = now + 1 s` under `mx_notify_lock`); a worker due earlier requeues itself for the rest (c6f3f2f93) |

Host test (0ffee402c): `e9810-eint-test.sh` now has 102 checks: a fake PMU fails each read/write
or never takes a write (save-read failure writes nothing; write, read-back and mismatch failures
restore; a failed restore stays owed, keeps the first saved value across the next install, and
a retry clears it) and every arming refusal. The R1-S2 pattern (ownership only after a confirmed
write) fails 4 of them. r1 is build-only like r0.

### Sol R2 (9c2bb44b9: R1-S1, S2, S4, S5, S6 resolved) and r2

| # | Finding | Fix |
|---|---|---|
| R2-S1 (R1-S3) | the AP time given to a bad-index VDIS sample can be later than the ring time of the next valid sample: `lastTimestamp` went backwards | `ssp_data.c get_timestamp()`: the sample is consumed (its 8 time bytes skipped) and dropped through the bypass path's `skipEventReport`; `lastTimestamp` untouched; counted (`ts_bad_index`) and logged ratelimited (`VDIS ts_index N out of range (K so far): sample dropped`). Chosen over clamping because a dropped gyro sample is an ordinary gap for the HAL (frames are lost the same way on any hub resync), while a clamp would give the next valid samples a time that is not theirs. VDIS is gyro only and gyro is never batched, so the batch path cannot reach it (646369268) |
| R2-S2 (R1-S7) | the next permitted refresh was set before `mx_update()`, which may wait for `m->lock` longer than 1 s | `max77705-ro-battery.c mx_notify_work()`: the deadline (`notify_next = jiffies + 1 s`) is set under `mx_notify_lock` after `mx_update()` completes; every queued run rechecks it first and requeues itself for the rest; the work never runs concurrently with itself (0eeae5404) |

## 2. Items: what 4.9 does, what S3 ports, what stays out

### 2.1 SHUB_INT and HIFI/VDIS timestamps — ported

4.9 (`ssp_dev.c:390-399, 793-805`, DTS49 442-449 and `pinctrl@14050000` gpa4): gpa4-0 is an EINT
input (function 0xf, pull-down, drive 3), requested falling-edge, disabled at once and switched
with SSP (`ssp_enable()`). Its handler stores the AP time of each edge in a 1000-entry ring
(`ts_index_buffer`). In VDIS mode (camera gyro sync: gyro delay `CAMERA_GYROSCOPE_VDIS_SYNC`) the
hub sends a ring index with each gyro sample, and the parser uses the stored edge time. gpa4 has
two per-pin alive EINTs on GIC SPI 446/447 (4.9 DT); 6.12 described none, so it treated gpa4 as a
muxed bank ("irq number for muxed EINTs not found") and S2 ran without the IRQ.

S3:
- DT (`exynos9810-crownlte-romram-shub-s3.dtsi`): gpa4 `interrupts = <0 446 4>, <0 447 4>`, the
  `ssp-shub-int-pins` group (gpa4-0, 0xf, pud 1, drv 3), `ssp-shub-int-gpios` on the hub node.
- `ssp_dev.c`: the gpio is taken as is; `request_irq(IRQF_TRIGGER_FALLING | IRQF_NO_AUTOEN)`
  (4.9's request + `disable_irq()` without the window). `ssp_enable()` switches it with SSP. The
  IRQ state is tracked on its own (`shub_int_on`) and changes with `bSspShutdown` under a new leaf
  mutex `ssp_state_lock`, so concurrent `ssp_enable()` callers (comm_mutex holders, the
  `enable_irq` store, lhd's ESW control write) cannot unbalance the IRQ depth (4.9 could).
- The ring is shared by the hard IRQ handler and the parser: a new irq-safe `ts_lock` covers the
  handler, the parser's VDIS fill/read, the VDIS on/off reset (`ssp_ts_stacked_reset()`) and
  `ssp_reset_batching_resources()`.
- Hardening: the ring index comes from the hub. 4.9 used it unchecked: an index >= 1000 read past
  the buffer and made the fill loop never end (interrupts off since S3 holds `ts_lock` there).
  S3 checks it; since R2-S1 such a sample is dropped without touching `lastTimestamp`
  (`VDIS ts_index N out of range (K so far): sample dropped`, ratelimited).
- Teardown (R16/R17 removal): `ssp_shub_int_release()` turns it off and frees it after SSP is off.
  Probe failure after the request frees it.
- Not a wake source (4.9 neither). gpa4 has no bit in the PMU wake mask anyway (2.2).

### 2.2 EINT wake mask and filters in pinctrl — ported (generic, DT-driven for exynos9810)

4.9: `exynos_wkup_irq_set_wake()` keeps one u32 mask, bit `2 * eint_offset + pin`, 1 = masked
(`pinctrl-exynos.c:448-466`); `exynos_prepare_sys_powerdown()` writes it to PMU 0x60c at every
system power-down (`exynos-powermode.c:632-640`). Filters (`:340-380, 600-630, 727-805`): every
gpa EINT runs the digital filter (EN | SEL = 0xc0 per pin), switched to the analog filter
(EN = 0x80) for the sleep and back to digital at resume. CMGP banks always EN only.

6.12 before S3: the bits were tracked but never written ("No retention data configured bank with
external wakeup interrupt. Wake-up mask will not be set."), 0x60c stayed 0 (every EINT may wake),
the filters were never touched (gpa2 FLTCON1 read 0x0 at boot in s1b-r6), and the one global
mask was shared with the CMGP controller, whose gpm offsets (0x00..0x4c) gave shifts up to 152
(undefined for >= 64; 4.9 folded gpm0..3 onto the gpa bits).

S3 (`pinctrl-exynos.c`, matched by the existing first compatible `samsung,exynos9810-wakeup-eint`
of both 9810 wakeup controllers):
- `exynos9810_wkup_irq_chip`: the exynos7 register layout with its own `irq_set_wake`.
  - Armed ALIVE controller: the bit is computed by `e9810_wake_bit()` (host-tested): gpa0..gpa3
    own bits 0..31, gpa4 has none (wake refused with -EINVAL and a log line, as 4.9 could not wake
    on it either). The mask is updated under a raw spinlock.
  - Any other controller (CMGP, or ALIVE without the DT property): accepted as software-only and
    logged; it never touches the armed mask. Without an armed controller the old per-SoC soft
    mask is tracked with bounded shifts.
- Arming (`exynos9810_eint_wake_init()`, at probe) needs, on the pinctrl node,
  `samsung,eint-wakeup-mask-offset = <0x60c>` (any other value: not armed) and
  `samsung,pmu-syscon`. It is refused when the exynos9810-pm node is available with `"c"` in
  `samsung,suspend-s1` (the S1c diagnostic owns 0x60c and the gpa2 filter in such a DTB), when a
  second controller claims it, or when the PMU regmap is missing. Refused means nothing is written.
- Write of 0x60c: a syscore suspend callback (interrupts off, after every driver's suspend and
  noirq wake setup): read the current value, write the mask, read back. A failed write or a
  read-back mismatch puts the old value back and **refuses the sleep** (-EIO), so the phone never
  sleeps with a wake mask it cannot rely on. The syscore resume writes the saved value back
  (logged, `MISMATCH` if it does not read back). 0x60c therefore differs from its boot value only
  during a system sleep. Syscore runs only for a platform (deep) sleep, which 6.12 does not have
  yet (suspend S1 track); s2idle never writes it.
- Filters, armed controller only: at probe every gpa pin to digital (0xc0, 4.9 init), at
  suspend_late every wake bank to analog (0x80), at resume_early back to digital (4.9 resume).
  `e9810_fltcon_value()` (host-tested) changes only the bytes of the bank's pins (gpa4: bytes 0-1
  of FLTCON0; 4.9 the same). Each RMW under the bank lock.
- At probe, before a bank's chained parents are installed (S3 adds gpa4's, SPI 446/447), the
  armed controller masks every EINT of the bank (no IRQ can be requested yet; request/startup
  unmasks). An EINT left unmasked by the boot loader would otherwise reach a chained handler with
  no mapped child and storm. Logged only if it changes something (s1b-r6 read gpa2 MASK 0xff).

Coordination with S1c (suspend-s1.md 3.10): S1c writes 0x60c and gpa2 FLTCON1 itself during its
one diagnostic sleep. **Rule:** a DTB arms either S1c (`samsung,suspend-s1` contains "c") or the
pinctrl wake mask (`samsung,eint-wakeup-mask-offset`), never both. The S3 DTB has no S1c and the
S1c DTB has no wake-mask property; if both ever meet, pinctrl refuses to arm and logs
`the S1c diagnostic owns PMU 0x60c and the gpa filters in this DTB: not armed, nothing written`.
When the suspend track merges, the S1c code should take its mask from the pinctrl mask instead of
its own constant (r8 used 0xffefffff = only bit 20).

Which EINTs get a wake bit: only those whose driver calls `enable_irq_wake()`. In the S3 DTB that
is HOST_REQ (gpa1-7, bit 15) while lhd holds ttyBCM, plus any int7 driver that does so (Wi-Fi/BT
host wake). The power key (gpa2-4, bit 20) and the PMIC IRQ (gpa0-1, bit 1) work the same way
once a driver owns them: int7 has no gpio-keys node and no S2MPS18 IRQ user, so today nothing
enables their wake. That is the suspend track's (a gpio-keys node with `wakeup-source`, and the
PMIC RTC IRQ). The host test checks bits 1, 15 and 20 and that gpa0..gpa3 cover 0..31 once.

### 2.3 HOST_REQ as a wake source — ported, and made effective for s2idle

4.9: ttyBCM open calls `enable_irq_wake()`; `bcm_spi_suspend()` disables the IRQ and flushes the
worker; the PMU EINT wake bit (2.2) wakes the SoC from a real sleep, and resume re-enables the IRQ.

6.12 has no real sleep yet; Android suspends to s2idle, where an IRQ the driver disabled can never
fire, so the hub could not wake the AP at all. S3 (`bcm_gps_spi.c`):
- `bcm_spi_suspend()`: after the flush, while lhd holds ttyBCM, the wake is enabled and RX is not
  paused, the IRQ is enabled again. The IRQ core then arms it for wakeup (s2idle) and the EINT
  keeps its PMU bit (deep sleep).
- The handler queues nothing while suspending (as before). If it fires then, it disables the IRQ
  (as before) and calls `pm_system_wakeup()`: the suspend in progress is aborted or s2idle ends.
  Resume re-enables the level-high IRQ, which fires again and queues the worker.
- Not while RX is paused on a full ring (lhd is not reading; it would only re-fire).
- Close and retirement already disable the wake (S2).

### 2.4 Battery overheat notify — ported (to the 6.12 battery monitor)

4.9 (`ssp_iio.c:483-499`): every hub THERMISTOR event sets `POWER_SUPPLY_EXT_PROP_OVERHEAT_NOTIFY`
on "battery"; `sec_battery.c:4399-4404` then runs its monitor at once (re-reads temperatures and
applies the charging temperature policy).

6.12 has no Samsung battery driver; "battery" is the read-only `max77705-ro-battery` monitor
(int7), which never changes charging on temperature. S3 adds
`max77705_ro_battery_overheat_notify()`: the event refreshes the battery sample and the
power_supply uevent at once, coalesced to at most one refresh a second, and without the charger
watchdog kick (that stays on the regular 10 s monitor, so the only MAX77705 write keeps its rate).
The hub calls it from `report_thermistor_data()`. Any context (spinlock + delayed work); a
no-op before the battery driver probed or after it stopped (target cleared before its works are
cancelled). First use logs `max77705-ro-battery: overheat notify from the sensor hub: ...`.
What 4.9 additionally did (charging limits on overheat) belongs to a future writable charger
driver, not to the hub.

### 2.5 Haptic motor callback — ported (the hub side; no 6.12 caller yet)

4.9 (`ssp_motorcallback.c`, `ssp_dev.c:579-620, 835-850`, `ssp_i2c.c:1069-1093`,
`motor/sec_haptic.c:77-81`): the haptic driver calls `setSensorCallback(on, duration)`; on a
start of >= 20 ms or a stop of a reported start, a work sends `MSG2SSP_AP_MCU_SET_MOTOR_STATUS`
(0xC3, 1 byte) so the hub's motion algorithms can discount the vibration.

S3: `CONFIG_SSP_MOTOR_CALLBACK` defined, `ssp_motorcallback.c` rewritten around the same rule and
API (`include/linux/ssp_motorcallback.h`, `EXPORT_SYMBOL_GPL(setSensorCallback)`):
- 4.9 bugs fixed: a NULL dereference when haptics called before the hub probe, an inverted NULL
  check in `setMotorCallback()`, unchecked allocations in `send_motor_state()`.
- The hub registers under a spinlock at the end of its probe and unregisters at teardown, then
  drains the work (`cancel_work_sync()`, no hub lock held). Callable from any context.
- The motor workqueue is created before `bbd_register()` with a proper unwind.
- The message goes through `bbd_do_transfer()` (refused while SSP is off; not generation-tagged,
  it is AP state for whatever hub is current).

6.12 has no crownlte haptic driver yet (no `drivers/motor`); until one calls `setSensorCallback()`
nothing is sent. The hook is ready for it.

### 2.6 Thermistor sysfs — ported (read-only part)

4.9: `ssp_sensor/thermistor_channel_0/1` (0444) do a hub READ of
`MSG2SSP_AP_THERMISTOR_CHANNEL_0/1` and print degC through the DT tables; the vendor rc chowns them
`system radio`. The factory `thermistor_sensor/{thermistor_channel_*_ADC, threshold_up,
threshold_sub}` print raw ADC and the tables; the threshold stores rewrite the hub's overheat table.

S3: the two `ssp_sensor/thermistor_channel_*` are on the attribute allowlist. Rewritten as one
checked function (4.9 dereferenced an unchecked allocation and converted a failed read); a failed
read returns -EIO instead of an empty file. Mode **0440** (4.9: 0444): each read is a hub
transaction (and a timeout schedules a hub reset), so unprivileged readers must not be able to
spam it; the rc chown gives system and radio access as on 4.9.
**Left out:** `thermistor_sensor/*` (factory raw ADC; the threshold stores rewrite the hub's
table). Irrelevant for daily use: the temperatures are above, and the hub's thresholds come from
the DT at every init. The THERMISTOR IIO sensor (S2) is unchanged.

### 2.7 Barcode emulator (MOBEAM) — left out

4.9: `CONFIG_SENSORS_SSP_MOBEAM`, `factory/barcode_emul_tmg3992.c`: `/sys/class/sec/sec_barcode_emul/
{barcode_send, barcode_led_status, barcode_ver_check, ...}` and `proximity_sensor/barcode_emul_en`
drive the TMD4906 IR LED with a barcode pattern written by userspace (a hub write channel).
Consumers checked (2026-11-14, gekko `rom-ram/testroot`): only `init.samsungexynos9810.rc` and
`init.samsung.rc` chown the nodes; no vendor or system binary or library references
`sec_barcode_emul` or `barcode_emul` (the "barcode" strings in `libsec-ril-impl.so` and
`libexynoscamera3.so` are unrelated). It served Samsung's own apps (barcode beaming), which
Lineage does not ship; apps cannot reach `/sys/class/sec`. Irrelevant for daily use on this ROM,
and it would add a userspace-to-hub write surface. Not built (Makefile comment).

### 2.8 Passive grip/bio check — passed (from the S2 hardware logs)

4.9: grip (SX9320, `sensors.grip.so`) and HRM (MAX86915, `sensors.bio.so`) are separate I2C
drivers, not on the hub (design 1.1). S2 r13-r18 (`trial-romram-20261104\shub-s2-r1x\
serial-ready.bin`): the multi-HAL logs `SensorsBio: ... sensor list doesn't exist..`, keeps
running (`init.svc.vendor.sensors-hal-1-0 running` in all 15 snapshots per run) and sensorservice
lists 25 hub sensors (33 entries with AOSP fused). So both HALs tolerate zero sensors. Porting
SX9320 and MAX86915 is its own stage (not hub code). Note for that stage: on Samsung, grip drives
the modem's SAR back-off.

### 2.9 GNSS readiness — verified; one gap (wake) fixed in 2.3

Checked on the vendor image (`rom-ram/testroot/vendor`) and the r13-r18 logs:
- `init.gps.rc`: lhd (gps, `system inet net_raw`), gpsd (`-c /vendor/etc/gnss/gps.xml`, group
  `wakelock`), gllogd. The rc's `/sys/devices/platform/bbd.0/*` debug chowns fail harmlessly (no
  such nodes, as S2).
- lhd.conf paths: `/sys/class/sec/sensorhub/mcu_power`, `/sys/class/sec/gps/GPS_PWR_EN/value`
  (in-kernel claimant, S2), `/dev/bbd_patch`, `/dev/ttyBCM`, `/dev/bbd_control`, `/dev/bbd_sensor`:
  all present. lhd's other kernel paths (strings): `/sys/bbd/lk_enable` (S2 store) and
  `/sys/class/rfkill` (read). gpsd uses no device node; it talks to lhd over `tcp:127.0.0.1:300`
  (`lhd: OnIpcConnect` in r18) and keeps `/data/vendor/gps`.
- gpsd's `WakeLock(Acquire,GPSD)` go to `/sys/power/wake_lock`: `CONFIG_PM_WAKELOCKS=y`,
  `CONFIG_PM_AUTOSLEEP` off (Android suspends through the suspend HAL), as needed.
- The core power-up is `GPSD:CORE_ON` over `/dev/bbd_control`: `bbd_control()` passes it to
  `callback_bbd_on_control()` (`IsGpsWorking`), not on the refused debug list.
- GNSS RPCs: ids 0..31 pass the TX checks; content rules are audit-only (R13 F2). No kernel write
  beyond S2's section 3.
- No GNSS power, LNA or antenna control is in the kernel on 4.9 either (DTS49 `gps` node =
  GPS_PWR_EN only; the external LNA is the chip's `LhePinMux`).
- Gap: with the AP suspended, GNSS/sensor data could not wake it (2.3). Fixed. gpsd holds its own
  wakelock while navigating, as on 4.9.

### 2.10 Allowlists re-checked against the vendor userspace (S2 R4)

Sources: `sensors.sensorhub.so` (strings/symbols), every vendor/system binary or library that
names `/sys/class/sensors`, `ssp_sensor` or `/dev/ssp*`, the vendor rc files, and the r13-r18
logs (`[SENSOR CORE]`, `refused`, `S2 allowlist`, HAL tags).
- The HAL uses `ssp_sensor/{enable, ssp_control, ssp_flush}`, `hidden_hole/hh_check_coef`,
  `magnetic_sensor/name`, IIO `poll_delay`/`buffer/*`, `/dev/batch_io`, `/dev/ssp_sensorhub`.
  All present in S2. `libsensorlistener.so` reads `als_rear/name` and `hrm_sensor/name` (not hub);
  `sensors.grip.so`/`sensors.bio.so` use their own classes.
- `/dev/ssp_sensorhub` writes come only from `SensorHubDataWriter::inject_scontext_data()`, the
  SContext data-injection path (Android `DATA_INJECTION` mode, system-only, test). Normal context
  use reads library events (`SContext_Sensor::readEvents`). No `instruction ... refused` line in
  r13-r18. The instruction allowlist stays as S2 (library add/remove/data and the range-checked
  status notices); injection stays off.
- Added: `ssp_sensor/thermistor_channel_0/1` (2.6). Nothing else a normal feature needs was
  found missing; `mcu_reset`, `mcu_test`, `mcu_sleep_test`, `enable_irq`, `sensor_dump`,
  `data_injection_enable` and every factory attribute stay off.

## 3. Every hardware write S3 adds, and its gate

Anything not listed is unchanged from `sensors-s2.md` section 3 (S2's list still applies).

| When | Register | Value | Gate |
|---|---|---|---|
| boot (pinctrl ALIVE probe) | gpa0..gpa4 EINT_MASK (0x14050000 + 0x900 + eint_offset) | set every pin's bit, only if one was clear | DT `samsung,eint-wakeup-mask-offset` on the ALIVE node (S3 DTB only); before the chained parents are installed; logged when it changes |
| boot (same) | ALIVE FLTCON 0x800/0x804 (gpa0), 0x808/0x80c (gpa1), 0x810/0x814 (gpa2), 0x818/0x81c (gpa3), 0x820 bytes 0-1 (gpa4) | 0xc0 per pin (digital, 4.9 init) | armed controller only (property + PMU regmap + no S1c); before/after logged |
| boot (pinctrl config of the hub node) | gpa4-0 CON = 0xf (EINT), PUD = 1 (down), DRV = 3 | 4.9 `ssp-shub-int` | pin group of `sensorhub@0` |
| boot (hub probe) | gpa4 EINT_CON pin 0 = falling edge (0x700 + 0x10); GIC SPI 446/447 enabled as chained parents of gpa4 | `request_irq(..., IRQF_NO_AUTOEN)`; the EINT stays masked | DT `ssp-shub-int-gpios` + gpa4 `interrupts` |
| SSP enable/disable | gpa4 EINT_MASK bit 0 (0x910) clear/set | `enable_irq()`/`disable_irq()` | follows SSP (ESW:READY ... reset/session end/teardown), balanced by `shub_int_on` |
| any `enable_irq_wake()` on an ALIVE EINT | none (RAM mask only) | | |
| suspend_late (every suspend, incl. s2idle) | FLTCON of gpa0..gpa4 (as above) | 0x80 per pin (analog) | armed controller only |
| syscore suspend (deep sleep only) | PMU 0x14060000 + 0x60c | the wake mask (1 = masked; bits of wake-enabled gpa0..3 EINTs clear), read back | armed; mismatch: old value back and the sleep refused |
| syscore resume | PMU 0x60c | the value read before the sleep | only if written; read back, logged |
| resume_early | FLTCON of gpa0..gpa4 | 0xc0 per pin (digital) | armed controller only |
| bcm_spi_suspend (lhd holds ttyBCM, wake on, RX not paused) | HOST_REQ gpa1-7 EINT_MASK bit 7 clear (IRQ left enabled through the sleep) | `enable_irq()` | 2.3 |
| VDIS gyro | none (RAM) | | |
| thermistor_channel_0/1 read | SSP READ message to the hub (no register) | MSG2SSP_AP_THERMISTOR_CHANNEL_0/1 | allowlisted read; 0440 |
| haptics (when a driver calls) | SSP WRITE message `MSG2SSP_AP_MCU_SET_MOTOR_STATUS` (1 byte 0/1) | | registered hub, SSP on |
| overheat notify | MAX77705 reads (fuel gauge, charger, ADC) through the existing read path; no write | | `max77705-ro-battery` probed and not stopping; at most 1/s |

No PMIC register, no `/efs`, no storage and no hub flash is written. The only PMU register S3
writes is 0x60c, and only around a deep sleep.

## 4. Hard guards (additions)

| # | Guard | Where | Log |
|---|---|---|---|
| W1 | 0x60c written only by the armed ALIVE controller: offset must be exactly 0x60c, PMU via `samsung,pmu-syscon`, refused when S1c is armed or a second controller claims it | `exynos9810_eint_wake_init()` | `exynos9810 EINT wake: armed; PMU 0x60c (boot 0x...) ...` or `... not armed` |
| W2 | read-back of every 0x60c write; a failure restores the saved value (owned from the save on, R1-S2) and refuses the sleep | syscore suspend | `exynos9810 EINT wake: PMU 0x60c write ... failed ...: sleep refused; original value in place` (or `... NOT restored, still owed`) |
| W3 | 0x60c restored at resume; ownership ends only on a confirmed read-back; an owed restore is retried at the next syscore resume and at resume_early (R1-S2) | syscore resume, ALIVE resume_early | `exynos9810 EINT wake: PMU 0x60c back to 0x... after the sleep` / `... at resume_early (retry)` / `...: did NOT read back, still owed` |
| W6 | every arming prerequisite checked before any register write; a refusal writes nothing (R1-S6); syscore ops undone on a failed probe (R1-S5) | `exynos9810_eint_wake_prepare()`, `exynos9810_eint_wake_release()` | `exynos9810 EINT wake: not armed, nothing written: <reason>`; `... released (probe unwound)` |
| W4 | gpa4 / CMGP wake requests never touch the 0x60c mask; no shift >= 32 | `exynos9810_wkup_irq_set_wake()`, `e9810_wake_bit()` | `wake refused for irq N (gpa4-x): no bit ...`; `... software only ...` |
| W5 | unrequested EINTs masked before chained parents exist | `exynos9810_eint_mask_unrequested()` | `gpaN: EINT mask A -> B at probe` |
| H1 | VDIS ring index from the hub checked | `ssp_data.c get_timestamp()` | `VDIS ts_index N out of range` |
| H2 | SHUB_INT enable depth balanced under `ssp_state_lock` | `ssp_enable()` | (no "Unbalanced enable" WARN) |
| H3 | thermistor reads 0440 | `ssp_sysfs.c` | |
| G1 (S2) | the build guard runs unchanged (`s2` mode); MOBEAM is not built | Kbuild | `GUARD drivers/sensorhub (s2)` |

## 5. Lock order (S3 additions)

S2: `s2_gate -> s2_session_mutex -> s2_power_lock -> reset_mutex/xfer_lock -> ssp_pkt_lock ->
pending_mutex`; `ssp_enable_irq_lock -> ssp_enable_mutex -> comm_mutex -> ...`.

S3:
- `ssp_state_lock` (mutex, leaf): taken inside `ssp_enable()`, whose callers hold `comm_mutex`,
  `ssp_enable_mutex`, `s2_session_mutex`/`s2_power_lock` (retirement) or nothing. Inside it only
  `enable_irq()`/`disable_irq()` of SHUB_INT; `disable_irq()` waits for the SHUB_INT hard
  handler, which takes only `ts_lock`.
- `ts_lock` (spinlock, irq-safe, leaf): handler, parser, VDIS reset, batching reset.
- `ssp_motor_lock`, `mx_notify_lock` (spinlocks, leaf): only queue a work under them.
- `exynos9810_eint_wake.lock` (raw spinlock, leaf) under the irq desc lock (`irq_set_wake`), and in
  syscore with interrupts off. `bank->slock` for the FLTCON/EINT_MASK RMWs (existing lock of
  the pinctrl EINT registers).
- Synchronous waits added: `ssp_motor_unregister()` (`cancel_work_sync`, teardown, after
  `comm_mutex` is released; the work takes `comm_mutex` -> ... and never the gate or a device lock),
  `ssp_shub_int_release()` (`free_irq`, no lock held), `mx_cancel()` cancels the notify work (it
  takes the battery `m->lock` only). None waits while holding a lock its target takes (S2 R18
  audit rule).

## 6. Hash pins and artifacts

| Item | sha256 |
|---|---|
| Image r2 (0eeae5404, `/mnt/ssd/shub3/out`) | f627311c7d698a406d6694c452569f14beecee9fc04fc75208f85fd6a1cc30fa |
| config (= S2 r18 config, unchanged) | 4cf3fb2a4b61093aca2fc8dd440658303ba59f28e434ef4ee9db3b6e3948c90b |
| DTB `exynos9810-crownlte-romram-v23a-int7-shub-s3.dtb` | d2b24001326488a1734b9857bc2031a32ead0e2f426148b6c0240fbf4d3afe80 |
| ramdisk build-36 (unchanged from S2) | 4d68ab5e349575a7a1c10cbb4d426e4b68c425e42cda7677804e8e2c0631948b |
| loader r2 (shim bbea959, rebuilt per pack) | 27e9e439d97f7813a01fdf2a965416c1f64979a274a77ead04b7e7e80bb2a2b1 |
| `rom-ram/pack-romram-shub-s3-r2/recovery.img` | 0a409ebf403d35eeaa0dcd0ebdcda6ce68ba8ea7285e455e3a0ab13f5a2041dd |
| `pack-romram-shub-s3-r2/manifest.json` | ae60711173e3e67425be3ede90b7521eb3420268b9b0f4c7b859c7192688ba96 |

Superseded (do not flash): `pack-romram-shub-s3` (r0, recovery e8880dd7..., Image 5c9587b2..., fc4b3258b; Sol R1), `pack-romram-shub-s3-r1` (recovery f4297237..., Image 987f2dc7..., f708f1ff2; Sol R2).

Pack: `/mnt/ssd/shub3/pack-s3-r2.sh` (r0 `pack-s3.sh`, r1 `pack-s3-r1.sh`) (`KO=/mnt/ssd/shub3/out`, the S3 DTB, `SHIM=bbea9590b`, ramdisk
build-36, parent a8198be0). Restore RECOVERY 8763860c after a trial. PC copy:
`C:\Users\Patrick\tools\trial-romram-20261104\shub-s3-r2\`. **The ramdisk and recovery.img contain
device data (MACs, sensor calibration): mode 0600, never publish.**

### Build and test results

- `make O=/mnt/ssd/shub3/out ARCH=arm64 LLVM=-18 Image`: 0 warnings outside bcmdhd. W=1 clean
  for every changed object (`drivers/pinctrl/samsung/`, `drivers/sensorhub/**`,
  `drivers/power/supply/max77705-ro-battery.o`). Config unchanged (4cf3fb2a).
- Guard `scripts/crownlte-shub-guard.sh s2 drivers/sensorhub`: PASS (also in the build).
- `tools/testing/crownlte/shub-tlf-test.sh` (all S2 cases and models): PASS, 0 failures.
- `tools/testing/crownlte/e9810-eint-test.sh`: 102 checks, 0 failed (r1; the R1-S2 mutation fails 4).
- `tools/testing/crownlte/shub-s3-model.sh`: 4 scenarios PASS (S3 0 bad; 4.9/S2 18 of 20 bad
  for two concurrent enables).
- DTB: no dtc warning beyond S2 (36 each); the S2 DTB still rebuilds byte for byte (9a2447f6);
  the decompiled S2 -> S3 diff is only the model string, the two pinctrl properties, gpa4
  `interrupts`, the `ssp-shub-int-pins` group, the hub's `pinctrl-0` and `ssp-shub-int-gpios`,
  and phandle renumbering. No S1c node, no C2 arming, 0xff607000 reserved.

## 7. Expected PASS (when the owner resumes tests)

Boot, in addition to S2's section 6 lines:

```
samsung-pinctrl 14050000.pinctrl: exynos9810 EINT filters at boot: gpa0 0x.../0x... gpa1 ... gpa4 0x...
samsung-pinctrl 14050000.pinctrl: exynos9810 EINT filters now (0xc0 = digital, as 4.9): gpa0 0xc0c0c0c0/0xc0c0c0c0 gpa1 0xc0c0c0c0/0xc0c0c0c0 gpa2 0xc0c0c0c0/0xc0c0c0c0 gpa3 0xc0c0c0c0/0xc0c0c0c0 gpa4 0x....c0c0
samsung-pinctrl 14050000.pinctrl: exynos9810 EINT wake: armed; PMU 0x60c (boot 0x0) is written at system sleep from the wake-enabled EINTs and restored at resume
[SSP_IRQ]: SHUB_INT requested, falling edge, enabled with SSP (irq N)
[SENSOR CORE] ssp_sensor: 10 attributes, 5 factory/test attributes not created (S2 policy)
[SSP]: motor callback registered (setSensorCallback)
```

No `irq number for muxed EINTs not found` (the int7 LOG612 line) for 14050000 any more. When lhd
opens ttyBCM: `wake enabled for irq <h> (gpa1-7): PMU EINT wake mask bit 15`. After ESW:READY,
`/proc/interrupts` lists `ssp-shub-int`.

Over adb (read-only):

```
adb shell cat /sys/class/sensors/ssp_sensor/thermistor_channel_0     # e.g. 27 (degC)
adb shell cat /sys/class/sensors/ssp_sensor/thermistor_channel_1
adb shell grep -E "ssp-shub-int|ttyBCM" /proc/interrupts
adb shell cat /sys/kernel/debug/wakeup_sources 2>/dev/null | head   # optional
```

Suspend (screen off, cable state as the trial allows; s2idle on 6.12 today): each resume logs
`exynos9810 EINT filters after resume: ... 0xc0...`. With lhd running, a hub event during suspend
logs the suspend abort or an s2idle wake by the HOST_REQ IRQ (`/sys/power/pm_wakeup_irq` reads its
IRQ number); no `ssp ... timeout` storms afterwards.

PASS also needs everything S2 r18 passed (one session, the patch, ESW:READY, fw 19121600, live
accel, 0 resets, no WARN/BUG/lockdep).

## 8. Test plan: live gyro/mag/baro/prox events and a GNSS fix (proposal; tests are paused)

ROM-RAM has adb (root) but no app may be installed. What exists:
1. **System consumers** (no extra tools):
   - accelerometer: `settings put system accelerometer_rotation 1` (WindowOrientationListener);
   - light: `settings put system screen_brightness_mode 1` (adaptive brightness);
   - proximity: a Lineage feature that holds it (the "prevent accidental wake-up" proximity
     check, enabled in Settings > Display, then a wake with the sensor covered), or Ambient
     Display pickup;
   - then `dumpsys sensorservice`: "Active sensors", "Recent Sensor events", per-sensor rates.
   Gyroscope, magnetometer, barometer, rotation vector and step counter have no consumer in
   Lineage's base image, so they need a client.
2. **Proposed client, not built (no NDK on gekko or the PC):** `shub-sensor-probe`, a ~100-line
   NDK C program using `ASensorManager_getInstanceForPackage("shub-probe")`,
   `ASensorManager_getDefaultSensor(type)`, an `ALooper` event queue,
   `ASensorEventQueue_registerSensor(q, s, period_us, 0)`, printing rate, min/max and the first
   values for N seconds. Built with NDK r27 (`aarch64-linux-android34-clang -landroid`), pushed with
   `adb push` to `/data/local/tmp` and run from `adb shell` (no APK, no ramdisk change):
   `./shub-sensor-probe gyro 10`, `mag 10`, `baro 10`, `prox 10`, `rotvec 10`, `sigmotion 60`.
   PASS: gyro ~0 rad/s at rest and following a rotation; mag |B| 25-65 uT changing with heading;
   pressure 950-1050 hPa (barometric, steady +-0.1); proximity near/far on covering; wake-up
   sensors deliver with the screen off.
3. **GNSS fix:** `adb shell cmd location set-location-enabled true`, then a location request.
   Android's shell has no "request location" command (check `adb shell cmd location help` on the
   running build first). Options, in order: (a) a dex run with `app_process` from
   `/data/local/tmp` as root calling `LocationManager.requestLocationUpdates(GPS_PROVIDER, ...)`
   (needs Android build-tools `d8` on the PC; no APK); (b) the owner opens the Lineage camera with
   location tags on, outdoors. PASS: `bbd_control : GPSD:CORE_ON`, `dumpsys location` shows
   `gps` with satellites used and a fix within ~1 min outdoors (cold, no SUPL in ROM-RAM may take
   longer), no `ttyBCM TX refused`, no hub reset, lhd stays one session; with the screen off and
   navigation running, gpsd's wakelock holds and HOST_REQ wakes keep data flowing.
4. **Wake** (needs the suspend track for deep sleep; s2idle now): with lhd running and the screen
   off, `adb shell cat /sys/power/wakeup_count` before/after a hub event (e.g. a significant-motion
   listener from the client), and `/sys/power/pm_wakeup_irq`.

## 9. Failure signatures

| Log | Meaning | State |
|---|---|---|
| `exynos9810 EINT wake: mask offset 0x... is not 0x60c: not armed` / `no PMU regmap` / `already armed` | DT error | nothing written; wake software-only (S2 behaviour) |
| `exynos9810 EINT wake: the S1c diagnostic owns PMU 0x60c ...: not armed` | S1c and S3 armed in one DTB (rule violated) | pinctrl writes nothing; S1c behaves as in its own trial |
| `exynos9810 EINT wake: PMU 0x60c write 0x... failed (ret R, read back 0x...): sleep refused` | PMU write did not stick | every deep sleep is refused (battery drain, no dark phone); report |
| `exynos9810 EINT wake: PMU 0x60c back to ... MISMATCH` | restore did not read back | runtime 0x60c differs from boot (affects only later sleeps/idle states) |
| `wake refused for irq N (gpa4-x): no bit for it in PMU EINT_WAKEUP_MASK 0x60c` | a driver asked for wake on gpa4 | that IRQ cannot wake (4.9 neither) |
| `gpaN: EINT mask A -> B at probe` | the boot loader left EINTs unmasked | masked; expected harmless |
| `irq number for eint-gpa4-N not found` | DT gpa4 `interrupts` missing | no SHUB_INT; VDIS uses hub time |
| `[SSP_IRQ]: SHUB_INT request_irq(N) failed (E)` / `not used (no ssp-shub-int gpio or irq)` | DT/pinctrl | as above |
| `irq 446: nobody cared` / an interrupt storm on 446/447 | SHUB_INT pin floating or toggling with SSP on | VDIS only; report the rate |
| `[SSP_TIME] VDIS ts_index N out of range (K so far): sample dropped` | hub sent a bad ring index | that gyro sample is dropped (R2-S1); the stream stays monotonic |
| `show_thermistor_channel N - fail E` + read error EIO | hub READ failed (SSP off or timeout) | retry later; a timeout schedules a hub reset (as 4.9) |
| `[SSPBBD]: bcm_spi_suspend` followed at once by a resume, repeatedly | the hub keeps HOST_REQ high while the AP tries to sleep | expected while GNSS/sensor data flows; persistent with nothing running: report |
| `max77705-ro-battery: overheat notify ...` | first hub thermistor event | expected once per boot when the thermistor sensor runs |

## 10. Risks

- R1: the gpa filters run digital (0xc0) from boot on 6.12, where S2 ran them unfiltered (0x0):
  4.9's state on the same hardware, but new for the int7 EINT users (Wi-Fi/BT host wake, HOST_REQ).
  A digital filter of width 0 only delays an edge by a few filter clocks.
- R2: SPI 446/447 and SHUB_INT are new on 6.12. The SHUB_INT rate in VDIS mode is the gyro rate;
  the handler is a few instructions. Its EINT is masked whenever SSP is off.
- R3: HOST_REQ armed through suspend means every hub HOST_REQ wakes an s2idle AP (as the PMU bit
  did on 4.9 deep sleep). If the hub raised HOST_REQ for nothing, the AP would not stay asleep;
  4.9 had the same exposure.
- R4: the 0x60c write and its restore run only in a deep (platform) sleep, which 6.12 does not
  have yet; that path is untested until the suspend track lands. s2idle never writes 0x60c.
- R5: power key and PMIC wake need their drivers (gpio-keys, PMIC IRQ) on the suspend track; the
  pinctrl part is ready (bits 20 and 1, host-tested).
- R6: the motor callback has no caller on 6.12 until a haptic driver exists.
- R7: the overheat notify refreshes the read-only battery monitor; 4.9's charging limits on
  overheat need a writable charger driver.
- R8: thermistor reads are hub transactions; a stuck read times out after 1 s and schedules a hub
  reset (4.9 identical, rate-limited by S2 M2).
- R9: the pinctrl match entry `samsung,exynos9810-wakeup-eint` applies to every 9810 DTB built from
  this tree; without the arming property it behaves as before (software-only wake), except that
  the CMGP controller no longer writes into the ALIVE soft mask (out-of-range shifts gone).
- R10: everything here is build-only and Sol-reviewed only after this report.
