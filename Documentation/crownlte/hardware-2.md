# crownlte hardware stage hw2: touch commands + S Pen hook, thermal parity, mDNIe

Branch `crownlte-hw-2` from `crownlte-hw-1` 0227548c3 (hw1, reviewer-approved). Build only;
nothing here has run on the phone. Survey and gate list: `hardware-survey.md`.

Delivered: items 1-3 of the hw2 plan (touch, thermal, display). Items 4-6 (microSD, USB OTG,
NFC) are not in this stage; see section 5.

| # | Item | Result | Hardware writes | Gate |
|---|---|---|---|---|
| 1 | Touch `sec/tsp` commands | done | volatile Y771 mode registers 0x30/0x32/0x38/0xE5/0xED/0xEF | G-TSP-FW refused (firmware, NVM, calibration store) |
| 1b | S Pen hover -> touch scan mode | done | Y771 0xF3 (1 byte) | none |
| 2 | Thermal parity | done | none (ACPM TMU plugin requests as int10, kernel frequency limits) | none |
| 3 | Display mDNIe + lcd sysfs | done | volatile panel registers DF/DE/DD/E2 under level-2 key | G-PANEL-NVM refused |
| 4 | microSD | not in hw2 | - | G-SD |
| 5 | USB OTG / PD / DP | not in hw2 (partial code parked) | - | G-OTG, G-PD, G-PD-FW refused |
| 6 | NFC | not in hw2 | - | G-NFC-PWR, G-NFC-FW refused |

## 1. Touch: 4.9 `sec_cmd` interface (`drivers/input/touchscreen/sec_ts_y771.c`)

4.9: `drivers/input/sec_cmd.c` + `sec_ts/y771/sec_ts_fn.c` (about 100 commands, most of them
factory tests). Consumers on Lineage: `vendor.lineage.touch-service.samsung` (writes
`glove_mode,<0|1>` to `/sys/class/sec/tsp/cmd`, reads `cmd_result` = `glove_mode,1:OK`, checks
`cmd_list`; also tries `hover_enable`, `singletap_enable`, `set_game_mode`), the sensors HAL
(`ear_detect_enable`). `hover_enable`, `set_game_mode`, `ear_detect_enable` and
`prox_power_off` do not exist in the 4.9 y771 driver either: the HALs get "not supported" on
both kernels.

**Opt-in (r1):** everything in this section exists only with `samsung,hw2-touch-cmd` on the
touchscreen node (`exynos9810-crownlte-hw2-touch.dtsi`, in the hw2 trial and daily DTBs).
Without it the driver is exactly hw1: no `tsp` device, the new opcodes are refused by the write
allow-list, the S Pen hook is a no-op, and an IC reset re-sends SENSE_ON + touch functions only.

Ported (device `/sys/devices/virtual/sec/tsp`, as the vendor genfs labels):
- `cmd` (write `name,p1,p2,...`, decimal params, up to 8), `cmd_status`
  (WAITING/RUNNING/OK/FAIL/NOT_APPLICABLE), `cmd_result` (`<command as written>:<result>`),
  `cmd_list` (one name per line). r1: the 4.9 `USE_SEC_CMD_QUEUE` engine, separate from the
  hardware mode lock: one command runs at a time; a command written meanwhile is queued (up
  to 10, `-EBUSY` returned as 4.9; a full queue is reset with `-ENOSPC`); the mode commands
  and `not_support_cmd` release at once (4.9 `sec_cmd_set_cmd_exit()`), the info commands,
  `fw_update` and `run_force_calibration` stay running until `cmd_result` is read; reading
  `cmd_result` sets WAITING and starts the next queued command. A malformed parameter fails
  the command (`NG`) before anything is dispatched (4.9 returns before the dispatch).
- Listed commands: `get_chip_vendor` (SEC), `get_chip_name`, `get_fw_ver_ic` (`SE00xxyy`; 4.9
  put the panel revision in the first byte, not known here), `get_x_num`, `get_y_num`,
  `glove_mode`, `clear_cover_mode`, `dead_zone_enable`, `set_wirelesscharger_mode`,
  `brush_enable`, `set_touchable_area`, `not_support_cmd`. Unknown commands -> `NA` /
  NOT_APPLICABLE (4.9 `not_support_cmd`).
- Refused (gate **G-TSP-FW**, return `NG`, logged, not listed): `fw_update`,
  `run_force_calibration`, `set_tsp_test_result`, `clear_tsp_test_result`,
  `increase_disassemble_count`, `set_external_factory`, `set_mis_cal_spec`,
  `run_force_pressure_calibration`, `set_pressure_user_level`. The driver still has no flash,
  NVM or firmware opcode on its allow-list.
- Not offered: `spay_enable`, `aod_enable`, `singletap_enable`, `set_aod_rect`,
  `set_grip_data`, `external_noise_mode`. The wake gestures need the SPONGE library writes and a
  low-power suspend path (IC in LPM with a wake IRQ); the int10 touch driver keeps the IC fully
  on and has no suspend handling. Next touch step.

Writes (all volatile, 4.9 normal path, 1 byte unless noted; the opcode allow-list was extended
by exactly these):

| Opcode | When | Value |
|---|---|---|
| 0x30 SET_TOUCHFUNCTION (2 bytes) | glove_mode, clear_cover_mode, IC reset | default bits + glove bit 3 + cover bit 2 |
| 0x38 SET_COVERTYPE | clear_cover_mode 2/3, IC reset with a cover set | cover type (4.9 list; charger/nothing/unknown -> 0) |
| 0x32 SET_CHARGER_MODE | set_wirelesscharger_mode, IC reset when not "no charger" | bit0 no charger, bit2 wireless, bit3 battery pack |
| 0xE5 EDGE_DEADZONE | dead_zone_enable, IC reset once it was requested (also 0; r1, not in 4.9 reinit) | 0/1 |
| 0xEF SET_BRUSH_MODE | brush_enable, IC reset when on | 0/1 |
| 0xED SET_TOUCHABLE_AREA | set_touchable_area, IC reset when on | 0/1 |
| 0xF3 SET_SPENMODE | S Pen hook, IC reset when not global | 0/1/2 |

After an IC watchdog reset the modes are re-sent in the 4.9 `sec_ts_reinit()` order (cover,
functions, S Pen mode, brush, touchable area, charger). Mode writes are refused once the IC is
not running (probe failure, shutdown). Routine mode-write log lines are rate limited.

### 1b. S Pen hover -> touch scan mode (palm rejection)

4.9: `wacom_i2c.c` called `set_spen_mode()` (exported by sec_ts) which writes 0xF3:
- noise status packet (`0F`, bytes 10-11): `11 11` -> high noise (2), `22 22` -> global (0);
- first packet with the `tsp` bit while not in full scan -> local scan (1) unless high noise;
- full scan out (`tsp` clear while out of range) -> global (0) unless high noise;
- IC reset, stuck full scan (DSP reset), forced release -> global (0).

6.12: `include/linux/crownlte_touch_pen.h` `crownlte_touch_spen_mode(mode)`, called from
`crownlte_w9018.c` at exactly those points (new flag `tsp_noise_high`). The touch driver stores
the request and writes it from its own work item (any calling context, either probe order: a
request made before the touch probe is applied at its end; deduplicated; re-sent after an IC
reset). No W9018 behaviour changes otherwise.

Self-test: `hw2 selftest: touch PASS sec/tsp cmd interface (12 commands listed), S Pen
scan-mode hook registered, functions xx xx` (or `FAIL stage=sysfs`).

## 2. Thermal parity (`drivers/thermal/samsung/exynos9810_acpm_tmu.c`, `drivers/thermal/crownlte_sec_thermistor.c`, `exynos9810-crownlte-hw2-thermal.dtsi`)

4.9: ACPM TMU zones BIG/LITTLE/G3D/ISP with the ECT PIDTM/THERMAL trip sets, power_allocator,
BIG limited_frequency cap on plugin status 2, `sec_thermistor` AP/WF/PA NTCs on the SoC ADC.
Vendor consumer: `android.hardware.thermal-service.pixel` (names in `thermal-hal-names.md`, now
updated: every JSON name is provided).

| 4.9 | hw2 |
|---|---|
| BIG trips (cold 20, alerts 90/100/105, hot 115) | added (informational active/hot trips; the int10 110 C critical + control trips kept) |
| LITTLE cold/hot | added |
| G3D power_allocator, switch-on 80 C, control 88 C, sustainable power 2000 mW | added; guarded switch (stays step_wise until the GPU cdev is a power actor) |
| ISP cold/alerts/hot | added (`thermal-isp-0` stub cdev already in the base DT) |
| BIG limited_frequency 2496000 kHz on READ_TEMP status 2 | `samsung,limited-freq` (freq QoS max; the hotplug-level cap wins when both apply) |
| sec_thermistor ap/wf/pa | read-only zones `sec-ap-thermistor`, `sec-wf-thermistor`, `sec-pa-thermistor` (ADC ch 0/2/10, 4.9 tables) and the 4.9 `/sys/class/sec/<name>/{temperature,temp_adc,name}` |
| AP suspend/resume IPC to the TMU plugin | code present, **off** (`samsung,suspend-ipc` not set; the suspend track decides) |
| battery thermal (charge current) | not ported: charger writes (G-CHG) |

No PMIC/charger/TMU register write. After resume each sensor re-reads TMU CONTROL (read only);
a cleared CORE_EN stops that zone and the existing unreadable-sensor rule (10 failures ->
critical -> orderly shutdown) applies. `CONFIG_THERMAL_NETLINK` must stay off (the Pixel HAL
would otherwise rewrite trip points; see `thermal-hal-names.md`). Self-test at ~90 s:
`hw2 selftest: thermal PASS|FAIL` (every HAL zone/cdev name exactly once, zone temps -40..130 C).

## 3. Display: S6E3HA8 mDNIe + lcd sysfs (`drivers/video/fbdev/exynos/dpu_9810/panel_mdnie.c`)

4.9: `panel/mdnie.c` + `s6e3ha8.c` maptbl callbacks + `s6e3ha8_crown_a3_s0_panel_mdnie.h`
tables (copied verbatim by `tools/testing/crownlte/gen_mdnie.py`; source sha256
c5b70d4a..., checked against the 4.9 file). Consumers: Lineage LiveDisplay
(`mode`, `accessibility`, `lux`, `sensorRGB`), init rc, genfs labels on
`/sys/devices/platform/panel_drv@001/lcd/panel/mdnie/{mode,accessibility,sensorRGB,lux}` and
`.../lcd/panel/window_type`.

Ported: class lcd `panel` under `panel_drv@001` with `lcd_type`, `window_type`,
`manufacture_code`, `cell_id`, `octa_id`, `SVC_OCTA*`, `color_coordinate`,
`manufacture_date` (read-only, from the panel ID/info reads below); class mdnie `mdnie` with
`mode`, `scenario`, `accessibility`, `bypass`, `lux`, `mdnie`, `sensorRGB`, `whiteRGB`,
`night_mode`, `color_lens`, `hdr`, `light_notification`, `mdnie_ldu`,
`hmt_color_temperature`, `afc`. Defaults as 4.9 (mode AUTO, scenario UI). Stricter input
validation than 4.9 (sensorRGB needs three 0..255 values, bad accessibility counts -> -EINVAL).

Writes (volatile panel registers, the 4.9 MDNIE_SET_SEQ + AFC sequences):
`F0 5A 5A`, `DF` (55 bytes), `DE` (187 bytes), `DD` (19 bytes), `F0 A5 A5`; AFC off
`F0 5A 5A / E2 00 / F0 A5 A5` (default) or on `E2` + 44 bytes. Reads before the first write:
the 4.9 res_init reads (keys 1/2/3 on, A1, A1@4, D6, C9@1, keys off), ID 04, RDDPM 0A. Only
from one work item, inside the DECON command window (TE trigger masked, no frame in flight),
under `panel_lock` (serialised with brightness, status, ALPM, recovery), only when RDDPM shows
sleep-out + display-on; re-sent after resume, panel recovery and the ALPM cycle; bounded
retry. `DSIM_MAX_LONG` raised to 188 bytes for the DE packet (4.9 sends the same packet into
the same FIFO). No MTP/OTP/flash/gamma/power write (**G-PANEL-NVM** refused, not implemented).

DT opt-in `samsung,mdnie-at-ms = <10000>` on `panel_drv@001` (`hw2-display.dtsi`). Self-test:
`hw2 selftest: display PASS mdnie applied (...)` after the first apply.

## 3b. r1 (Sol R1 on c3c1ac5b6)

| Item | Fix | Where |
|---|---|---|
| R1-S1 blocker | Touch hw2 behind `samsung,hw2-touch-cmd`: sysfs, hook publication, expanded reset restore and the new opcodes only with it; hw1 DTBs unchanged (byte-identical) and their behaviour is the hw1 one | `sec_ts_y771.c`: allow-list :267, reset :479, opt-in :1613; `exynos9810-crownlte-hw2-touch.dtsi` |
| R1-S2 should | dead-zone requested -> restored after an IC reset, also 0 | `sec_ts_y771.c` :1067 |
| R1-S3 should | 4.9 sec_cmd queue/busy/exit semantics on `cmd_lock`, separate from `mode_lock` | `sec_ts_y771.c` `sec_ts_cmd_exit()` :1341, `sec_ts_cmd_run_next()` :1358, `cmd_store()` :1425 |
| R1-S4 nit | malformed parameter -> FAIL/`NG` before dispatch, no state change or write | `sec_ts_y771.c` :1388 |
| R1-S5 nit | managed cleanup (registered after the IRQ): remove `tsp` (kernfs drains callbacks), unpublish the hook, stop mode writes, drain both works, before the IRQ and the state are freed; also from `.shutdown` | `sec_ts_y771.c` `sec_ts_hw2_stop()` :1522, :1564 |
| R1-S6 nit | `IS_REACHABLE` in the hook header; W9018 `depends on TOUCHSCREEN_SEC_TS_Y771 \|\| !TOUCHSCREEN_SEC_TS_Y771` (never built in with a modular touch driver) | `include/linux/crownlte_touch_pen.h`, `drivers/input/tablet/Kconfig` |
| R1-S7 nit | every attempted level key counts as possibly on; key-off is retried (3x) inside the same window; a key left on blocks every mDNIe write (only key-off is sent at the next window, after the RDDPM check); after 5 windows mDNIe stops (`failed`, `pr_crit`) until the next panel reset/sleep cycle (`DPU_MDNIE_EV_PANEL_RESET`) | `panel_mdnie.c` `md_keys_off()` :588, `md_read_info()` :614, `md_send()` :643, work :767, :841, event :924 |
| R1-S8 nit | RDDPM (normal display) checked before any keyed sequence, global-parameter write or info read | `panel_mdnie.c` :756 |

r1 build: config unchanged; W=1 0/0 on `sec_ts_y771.c`, `crownlte_w9018.c`, `panel_mdnie.c`;
Image 0 warnings, 7d06de67; guard pass; DTBs trial hw2 5e5cd3f4, daily hw2 ac7ef6c2 (both with
the touch opt-in); hw1 trial/daily byte-identical (93157c30 / c68265a1, no opt-in). Pack
`rom-ram/pack-romram-hw2-r1`, PC `trial-romram-20261104\hw2-r1\`.

## 3c. r2 (Sol R2 on 6de51d682: R1-S1/S2/S6/S8 resolved; four items)

| Item | Fix | Where |
|---|---|---|
| R2-S1 (R1-S3) | `cmd_running` (a command owns the interface) and `cmd_executing` (its dispatch is in progress) are separate, both under `cmd_lock`. `cmd_store` takes ownership and starts executing in one locked step; the dispatch publishes result + state, clears executing and (for exit commands) releases in one locked step; a `cmd_result` read waits (interruptible, 5 s, then -EBUSY) for a dispatch in progress, then returns that command's result and releases only it; the queue work takes a command only while owned, not executing and not stopped | `sec_ts_y771.c` `sec_ts_cmd_exit_locked()` :1357, `sec_ts_cmd_take_locked()` :1368, `sec_ts_cmd_execute()` :1383, `cmd_result_show()` :1515 |
| R2-S2 (R1-S4) | every comma-separated field after the name is parsed, a final empty one included: `clear_cover_mode,2,` fails with `NG` before dispatch | `sec_ts_y771.c` :1399 |
| R2-S3 (R1-S5) | the reset path queues the S Pen work under `mode_lock` (it only gets there while live); the cleanup clears `hw2_live` under the same lock and sets `cmd_dead` under `cmd_lock` before its final `cancel_work_sync()`s | `sec_ts_y771.c` :1089, :1588 |
| R2-S4 (R1-S7) | outstanding level keys are shared state, `dpu_dev.panel_keys_left` under `panel_lock`. Every panel command path (brightness, status, ALPM, recovery, mDNIe) enters through `dpu_cmd_window_begin()`, which first sends the key-off packets (FC, F0, 9F; 3 tries each; a key counts as off when its packet went out without a DSIM error: the DDI has no readable key state) and refuses the window (-EIO) while one stays possibly on. Only the panel recovery may proceed (`dpu_cmd_window_begin_keys(..., true)`); its hardware reset pulse clears the keys. mDNIe publishes its leftover keys there; its failed state ends only when no key is outstanding | `decon_drv.c` `dpu_panel_keys_off()` :3622, `dpu_cmd_window_begin_keys()` :3650; `dpu9810.h` :312; `panel_recovery.c` :743, :822; `panel_mdnie.c` `md_keys_account()` :696, :826 |

Without the hw2 mDNIe opt-in nothing ever sets `panel_keys_left`, so the command window behaves as
before. r2 build: config unchanged; W=1 0/0 on `sec_ts_y771.c`, `panel_mdnie.c`, `decon_drv.c`,
`panel_recovery.c`; Image 0 warnings, d21bcb1e; guard pass; DTBs unchanged (hw2 trial 5e5cd3f4,
daily ac7ef6c2; hw1 93157c30 / c68265a1 byte-identical). Pack `rom-ram/pack-romram-hw2-r2`.

## 3d. r3 (Sol R3 on 671d33754: R1-S4/S5 resolved; two items)

| Item | Fix | Where |
|---|---|---|
| R3-S1 blocker | **Key recovery.** When a command window finds level keys still possibly on after the bounded key-off retries, it queues the panel recovery work as a *key recovery*: a reset-pulse run outside the boot-once rule (`pr_done`) and without the ELVDD gate, at most 3 per 10 min with a backoff of 5 s doubling to 5 min (`dpu_panel_keys_recover()`). Commands are refused only while such a run is queued or running. After it: keys cleared -> normal; keys still on (reset refused or failed, or a level-1 DT without reset pulse) -> **degraded**: every command window proceeds with the keys possibly on (rate-limited warning) and key recoveries keep being tried at the rate limit, never permanently off. If no key recovery can run at all (recovery not configured, rate limit reached), the display goes degraded at once. After every key recovery the panel state is replayed through `dpu_panel_reapply_state()` (r4; see 3e). mDNIe's first apply waits until the boot recovery run has ended | `decon_drv.c` `dpu_panel_keys_recover()` :3655 (limits :3643), degraded/refuse :3708-:3723, `pr_armed` :4106; `panel_recovery.c` key run :733, ELVDD bypass :650, end :838-:855; `panel_mdnie.c` :736; `dpu9810.h` :321 |
| R3-S2 nit | queue overflow drops the queued entries only; the active command keeps its ownership until its own completion or result read releases it | `sec_ts_y771.c` :1473 |

**Corrected in r4:** brightness control and panel power-off on screen off are **not** in this
tree. The backlight device is read-only (`panel_ro.c`: every brightness change, including
setting 0, returns -EPERM; writing the current value returns 0; int6+ design), the only brightness ever sent is the one-shot boot sequence
(`pb_target`, the 4.9 44700 row), and `FB_BLANK` is accepted and ignored (the panel is not
powered off). Both are being added by the display track (`crownlte-sleep-2`). Degraded mode
therefore keeps the existing command paths running but does not make screen-off work; its log
line says so. The r3 post-recovery `pb_work` queue was ineffective (`pb_bright_once()` is
once-only) and is replaced in r4 by `dpu_panel_reapply_state()`.

r3 build: config unchanged; W=1 0/0 on `sec_ts_y771.c`, `panel_mdnie.c`, `decon_drv.c`,
`panel_recovery.c`; Image 0 warnings, a6d262e0; guard pass; DTBs unchanged (hw2 trial 5e5cd3f4,
daily ac7ef6c2; hw1 93157c30 / c68265a1 byte-identical). Pack `rom-ram/pack-romram-hw2-r3`.

## 3e. r4 (Sol R4 on d34bd7745: three items)

Verified level-key bytes (4.9 `drivers/video/fbdev/exynos/panel/s6e3ha8/s6e3ha8_crown_a3_s0_panel.h:648-653`;
the same in this tree's `panel_recovery.c` tables and the 4.9 `crown_a3_s0_level{1,2,3}_key_{enable,disable}`
packets, lines 944-949):

| Key | Register | On (ENABLE) | Off (DISABLE) |
|---|---|---|---|
| KEY1 | 9F | `9F A5 A5` | `9F 5A 5A` |
| KEY2 | F0 | `F0 5A 5A` | `F0 A5 A5` |
| KEY3 | FC | `FC 5A 5A` | `FC A5 A5` |

| Item | Fix | Where |
|---|---|---|
| R1-S7 should | Two packets had KEY1 inverted: the shared key-off table sent `9F A5 A5` (KEY1 **on**) as "off", and mDNIe's `md_key1_on` sent `9F 5A 5A` (KEY1 **off**) as "on", so an info read left KEY1 enabled while the software reported it off. Now one table in `dpu9810.h` (`DPU_KEYn_{ON,OFF}_VAL/_PKT`) with `static_assert`s against the 4.9 bytes and on != off; every keyed packet in `decon_drv.c`, `panel_mdnie.c`, `panel_recovery.c` and `panel_bright.c` (incl. the 8 step-table entries) uses it; no literal key packet is left in the display code. Pairing re-checked: mDNIe info read (key1/2/3 on -> `dpu_panel_keys_off()` by bit), mDNIe send (key2 on/off), every recovery `PR_KON`/`PR_KOFF` pair, brightness/ALPM steps | `dpu9810.h` :395-:416; `decon_drv.c` :3626; `panel_mdnie.c` :184; `panel_recovery.c` :116; `panel_bright.c` |
| R3-S1 blocker | `dpu_panel_reapply_state()` (panel_lock held) is THE hook that replays panel state after a panel reset: today it re-sends the boot brightness sequence for real through the boot path (`pb_bright_send()`, no once-only gate) once the boot run has happened; the key recovery calls it under the same panel_lock. `crownlte-sleep-2` extends it with user brightness and power state. Section 3d corrected (above); degraded-mode log states that brightness control and screen-off power-off are not in this tree | `panel_bright.c` `pb_bright_send()` :693, `pb_bright_once()` :734, `dpu_panel_reapply_state()` :752; `panel_recovery.c` :857; `decon_drv.c` :3718 |
| R3-S2 nit | `cmd_reserved` distinguishes an owner reserved by an exit for a queued command (not yet taken) from an executing / awaiting-result command; taking the command clears it; an overflow that discards the queue releases a reservation | `sec_ts_y771.c` :236, exit/take, :1487 |

r4 build: config unchanged; W=1 0/0 on `sec_ts_y771.c`, `panel_mdnie.c`, `decon_drv.c`,
`panel_recovery.c`, `panel_bright.c`; Image 0 warnings, 32b3e38a; guard pass; DTBs unchanged
(hw2 trial 5e5cd3f4, daily ac7ef6c2; hw1 93157c30 / c68265a1 byte-identical). Pack
`rom-ram/pack-romram-hw2-r4`.

## 4. Build

Commits: see `git log 0227548c3..` (touch, thermal, display, DT/config, doc).

- Config `crownlte-hw2.config` = `crownlte-hw1.config` + `CROWNLTE_SEC_THERMISTOR`,
  `FB_EXYNOS9810_PANEL_MDNIE` (selects `LCD_CLASS_DEVICE`).
- W=1, 0 warnings / 0 errors: `sec_ts_y771.c`, `crownlte_w9018.c`,
  `crownlte_sec_thermistor.c`, `exynos9810_acpm_tmu.c`, `panel_mdnie.c`, `decon_drv.c`,
  `dsim_cmd.c`, `panel_bright.c`, `panel_recovery.c`.
- Image 0 warnings, 22cf7cc9; S2 sensor-hub guard pass.
- DTBs (36 dtc warnings each, as int10): trial `exynos9810-crownlte-romram-v23a-hw2` 5bcad460,
  daily `exynos9810-crownlte-hw2` c0aeb5a1; the hw1 trial/daily DTBs rebuild byte-identical
  (93157c30 / c68265a1).
- Pack `rom-ram/pack-romram-hw2`, ramdisk build-37 unchanged (no HAL needed a ramdisk change),
  PC `trial-romram-20261104\hw2\`.

## 5. Not in hw2 (next)

- **microSD (G-SD)**: design in `hardware-survey.md` 3.1 (dwmmc2 at 11500000, platform name
  `11500000.dwmmc2` for vold, CD gpa1-5, S2MPS18 card rails behind G-SD).
- **USB OTG / PD / DP (G-OTG, G-PD; G-PD-FW refused)**: a partial, unreviewed, unbuilt-as-a-set
  attempt (MAX77705 USB-C status reader, gated OTG boost writer, PHY host-mode changes) is
  parked outside the tree at gekko `/mnt/ssd/hw2/salvage-2100/` (`otg-tracked.diff`,
  `otg-files/`). Not committed.
- **NFC (G-NFC-PWR, G-NFC-FW refused)**: design in `hardware-survey.md` 3.2.
- Touch wake gestures (spay/aod/singletap) need a touch suspend/LPM path.

## 6. Owner test plan (hw2 trial)

All hw1 checks still apply. Then:
1. `dmesg | grep "hw2 selftest"`: touch PASS at probe, display PASS after ~10 s, thermal PASS
   at ~90 s.
2. Touch: `cat /sys/class/sec/tsp/cmd_list`; `echo glove_mode,1 > /sys/class/sec/tsp/cmd;
   cat /sys/class/sec/tsp/cmd_status /sys/class/sec/tsp/cmd_result` -> `OK`,
   `glove_mode,1:OK`; Settings -> Display -> touch sensitivity (Lineage) toggles it; touch
   with a glove. `echo fw_update > .../cmd` -> `fw_update:NG` and a "refused (gate G-TSP-FW)"
   log line.
3. Pen palm rejection: hover the S Pen while resting the palm on the screen: no palm touches;
   `dmesg | grep "op 0xf3"` shows 01 on hover in, 00 on hover out (first 64 logged).
4. Thermal: `for z in /sys/class/thermal/thermal_zone*; do echo $(cat $z/type) $(cat $z/temp);
   done`; `ls /dev/thermal/tz-by-name /dev/thermal/cdev-by-name`;
   `dumpsys thermalservice` (no HAL init failure); a sustained GPU load shows
   `thermal-gpufreq-0` cur_state rising above 80 C.
5. Display: LiveDisplay colour profiles change the picture;
   `cat /sys/class/mdnie/mdnie/mode`; `echo 1 > .../accessibility` (negative) and back to 0;
   screen off/on and a suspend keep the chosen mode.
