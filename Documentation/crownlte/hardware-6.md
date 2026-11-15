# crownlte hardware stage hw6: touch low power / wake gestures, grip fail-safe

Branch `crownlte-hw-6` from `crownlte-integration-13` d25685abe (int13 r1, Sol-approved). Build only;
nothing here has run on the phone. r1 = Sol R1 S1-S7 (section 5); r2 = Sol R2-S1 (section 6).

| # | Item | Result | Hardware writes | Gate |
|---|---|---|---|---|
| 1 | Touch low-power mode, double tap to wake, AOD touch, Samsung Pay swipe, single tap (4.9) | done, DT opt-in `samsung,hw6-touch-lp` (on in the hw6 DTBs) | touch IC RAM only (sponge parameters, gesture/power mode) | none needed (no PMIC/charger/firmware write) |
| 2 | Grip SAR fail-safe option | done, DT `samsung,grip-fail-safe-grip` / sysfs `fail_safe` (default off = 4.9) | none | - |
| 3 | abox debug/sysfs files for the audio HAL | **not done** (section 3: design for the next round) | - | - |

## 1. Touch low-power mode and wake gestures

### 1.1 What 4.9 does (crownlte-hid-kernel `drivers/input/touchscreen/sec_ts/y771`)

- Screen off = `sec_ts_input_close()`: if `lowpower_mode` (the sponge library flags) is non-zero the
  IC goes to its low-power mode, otherwise it is powered off. `sec_ts_set_lowpowermode(TO_LOWPOWER_MODE)`
  (sec_ts.c:2950): sponge flags (`SPONGE_WRITE_PARAM` 0x91 `00 00 <flags>` + `NOTIFY` 0x93),
  `WAKEUP_GESTURE_MODE` 0x39 = `(flags & 0x4e) >> 1`, `LPM_AOD_OFF_ON` 0x9B = 2 with AOD else 0,
  `SET_POWER_MODE` 0xE4 = 1, 50 ms, read back (5 tries), `CLEAR_EVENT_STACK` 0x62, fingers released,
  `enable_irq_wake()`. Before it, the UTC seconds go to the library (offset 0x10).
- Screen on = `sec_ts_input_open()`: `SET_POWER_MODE` 0 read back, `disable_irq_wake()`.
- Flags (sec_ts.h:533): SPAY bit 1, AOD bit 2, SINGLE_TAP bit 3, FORCE_KEY bit 6. Sec cmds
  (sec_ts_fn.c): `spay_enable`, `aod_enable` (+ the default AOD rect = max_coords - 1, 0, 0),
  `singletap_enable` (NG without the library), `set_aod_rect,w,h,x,y` (library offset 2, and 0x9B
  1/2 when in low power), `get_aod_rect` (read back and logged only), `set_lowpower_mode` (no effect).
  All need the library: `SPONGE_GET_INFO` 0x90 must start with the DT model name "N960".
  **There is no `aot_enable` in this 4.9**; double tap to wake is `aod_enable`.
- Gesture events (sec_ts.c:1380): in low power a double tap (AOD) reports **KEY_POWER** press/release,
  and this custom 4.9 pairs two single taps 40-450 ms apart within 250 (x and y) into KEY_POWER
  (`sec_ts_lpm_single_tap_dt2w()`); awake, every gesture reports `KEY_BLACK_UI_GESTURE` (0x1c7) and
  `scrub_pos` gives "id x y". Pressure (FORCE) events report KEY_HOMEPAGE with home-key haptics.
- `pressure-sensor` in the 4.9 DT sets FORCE_KEY at probe, so the 4.9 IC went to low power at every
  screen off. Every LPM interrupt takes a 500 ms wake lock.
- On the phone (the Lineage 16 vendor image): the power HAL's DoubleTapToWakeEnable writes
  `aod_enable,1/0` to `/sys/class/sec/tsp/cmd` (powerhint.json); `vendor.lineage.touch-service.samsung`
  uses `singletap_enable` (TouchscreenGesture, keycode 0x1c7, offered when `cmd_list` lists it),
  `glove_mode` and `cmd_list`. Samsung Pay / Samsung AOD (spay, set_aod_rect) have no user there.

### 1.2 The change

- `include/soc/samsung/exynos9810-touch-lp-model.h` (pure, host-tested): the screen plan
  `e9810_tlp_plan()` (sleep-2's `e9810_ts_plan()` plus WAKE_OFF, LP_EXIT, LP_ENTER, LP_SYNC,
  WAKE_ON, run in the order WAKE_OFF, IRQ_OFF, LP_EXIT, SENSE_OFF, SENSE_ON, LP_ENTER, LP_SYNC,
  IRQ_ON, WAKE_ON; a failed IC step stops and is retried at 100 ms doubling to 5 s), the suspend
  decision (r1), the 4.9 gesture decode with the held keys and the 4.9 single-tap pairing.
  - r1: the state has the wanted gesture flags and what the IC got (`ic_flags` of the verified
    entry, `aod_ic` = last 0x9B, `rect_dirty`), the wake policy (`may_wake` =
    `device_may_wakeup()`), the storm mask and the suspend fallback. Low power is "current" only
    when the entry was done with the wanted flags; otherwise the plan re-enters (wake off, IRQ off,
    a low power left with a verified exit, sensing on, entry). In a current low power LP_SYNC writes
    a dirty AOD rect (with AOD wanted) and the wanted 0x9B; the wake is armed exactly when the
    policy says (may_wake and no storm mask) and disarmed otherwise, at every apply.
  - Screen off with a gesture enabled: IRQ off, (LP exit if any, SENSE_ON if sensing was off), the
    4.9 entry with the wanted settings, IRQ on (no drain: the entry cleared the queue and gestures
    count), wake on as its policy.
  - Screen off without a gesture, or a system sleep with the screen on: wake off, IRQ off, LP exit if
    the IC may be in low power, SENSE_OFF (int13).
  - Screen on: wake off, IRQ off + LP exit if the IC may be in low power, SENSE_ON if off, drain, IRQ
    on, runtime modes re-sent (int12).
  - With no gesture and no low-power state the plan is exactly int13's (proven, 1.6).
- `drivers/input/touchscreen/sec_ts_y771.c`, only with `samsung,hw6-touch-lp` (needs hw2's
  `samsung,hw2-touch-cmd`; low power also needs sleep-2's `samsung,touch-follow-display`):
  - probe: `SPONGE_GET_INFO` read, library used if it starts with `samsung,touch-model-name`
    ("N960"); the probe flags written (4.9); `device_init_wakeup()`; input keys KEY_POWER and 0x1c7
    (+ KEY_HOMEPAGE with force key);
  - the six sec cmds above, listed in `cmd_list`; `scrub_pos` (0444); `lp_fallback` (0444, r1);
    r1 S1: they run under `screen_lock` (taken before `mode_lock`, the screen work's order), so
    an entry never mixes old and new flags; a failed rect write stays dirty (r1 S4); r2: before a
    command's immediate sponge flag write the applied flags are marked stale
    (`e9810_tlp_flags_written()`), so the screen work always exits and re-enters with the wanted
    settings, whatever that write returned and however many commands came first;
  - the plan in `sec_ts_screen_apply()`; LP entry/exit as 4.9; `lp_ic` is set before the entry and
    cleared only by a verified exit or an IC reset, so a failed entry is always exited before
    SENSE_OFF/SENSE_ON or a new entry; `lp_ok` is cleared at the start of every exit attempt (an
    exit can land while its read back fails); with AOD the rect is written at every entry (also
    after an IC reset nobody saw while sensing was off; its failure fails the entry, r1 S4);
  - every release-all (IC reset, queue overflow, IRQ off, LP entry/exit) also releases a
    gesture-held KEY_HOMEPAGE (4.9 `sec_ts_locked_release_all_finger()`, r1 S5);
  - r1 S6: the storm guard (1000 IRQs without events) masks the IRQ with its own disable depth; with
    hw6 that mask is part of the low-power state: the screen work runs at once and disarms the wake
    (an asserted line must not keep waking or aborting a sleep), and the IRQ comes back after 1 s,
    doubling per trip up to 5 min (back to 1 s once real events come), then the wake is re-armed.
    Without hw6 the int13 behaviour stays (masked for the boot);
  - IRQ thread: a 500 ms wakeup event in low power (4.9 wake lock); gesture events decoded and
    reported as 4.9; an IC reset in low power drops coordinates and runs the screen work at once
    (`mod_delayed_work`, also over a pending retry), which re-enters low power (after a reset also
    the AOD rect, as 4.9 `sec_ts_reinit()`);
  - the 109 s self-test prints a hw6 line (entries/exits/errors, wake bit, gesture counts).
- Write allowlist: exactly the 4.9 shapes (`0x91` only `00 00 x`, `02 00 + 8`, `10 00 + 4`; `0x92`
  only the address `02 00`; `0x9B` 0-2; `0xE4` 0-1; `0x39` 1 byte; `0x62`, `0x93` no data); reads
  `0xE4` (1), `0x90` (10), `0x92` (8). Every other opcode is still refused.

### 1.3 Differences from 4.9 (deliberate)

| 4.9 | here | why |
|---|---|---|
| FORCE_KEY at probe (DT pressure-sensor): low power at every screen off | DT `samsung,touch-lp-force-key`, **not set** in the hw6 DTBs | Lineage has no pressure home key user; int13's SENSE_OFF draws less; home-key haptics would need G-HAPTIC. One DT line restores 4.9. |
| power mode read back wrong 5 times: goes on | a failure, retried | never claim low power the IC did not confirm |
| LPM IRQ waits for `resume_done` (500 ms) | no wait | 6.12 replays a wake IRQ after the I2C noirq resume |
| home-key haptics, `prox_power_off`, KEY_INT_CANCEL | not done | G-HAPTIC; no Lineage user |
| after an IC reset in LPM: `sec_ts_reinit()` (flags, 0x39, 0xE4, rect) | the full entry (UTC, flags, 0x39, 0x9B, 0xE4, clear, rect) | the same writes plus the ones of the normal entry |
| 0x9B: AOD ? 2 : 0 at the close, 1/2 for set_aod_rect in LPM | one rule: no AOD 0, AOD with an all-zero rect 1, else 2; kept equal in low power | r1 S1: the last request wins whatever the order |
| `set_aod_rect` while a close runs: either order | serialised (commands under screen_lock) | r1 S1 |
| a failed rect write is lost | kept dirty, written at the next entry/sync | r1 S4 |
| storm: n/a (4.9 has no storm guard) | masked IRQ disarms the wake, recovers after a bounded back-off | r1 S6 |

`aot_enable` was asked for but does not exist in this 4.9 (or on the phone's HALs): not added.

### 1.4 Wake source and deep sleep

The touch IRQ (gpa1-0, PMU 0x60c bit `2 * eint_offset + 0` of gpa1) is armed with `enable_irq_wake()`
(the S3 pinctrl wake mask, written to 0x60c by its syscore suspend) only in low power. While armed the
driver adds the bit to sleep-1's required wake bits with the new
`exynos9810_sleep_wake_require(irq, on)` (`include/soc/samsung/exynos9810-sleep.h`,
`drivers/soc/samsung/exynos9810-sleep.c`): `e9s_enter()` checks `samsung,required-eint-wake-bits |
runtime bits` against the armed 0x60c, so a deep sleep with the touch bit masked is refused
(E9810_REF_WAKE), as for the power key. Leaving low power drops the bit and the wake. With
`power/wakeup` disabled by userspace the IRQ is not a wake source (4.9 `device_may_wakeup()`).

### 1.4b System suspend with low power wanted (r1 S2)

The screen work is freezable: during a sleep a failed entry or wake arming would stay failed for
the whole sleep. So `sec_ts_pm_suspend()` runs the plan and then `e9810_tlp_suspend_decide()`: with
low power wanted it must be established (entry with the wanted settings, AOD settings in sync, IRQ
live, wake armed as its policy). If not, the suspend is refused (-EBUSY; no `.resume` follows, so
the state is restored there), at most `E9810_TLP_SUSPEND_TRIES - 1` = 2 times per screen-off
interval; at the 3rd attempt without it the driver gives low power up until the next screen on:
SENSE_OFF, wake off (their failure does not block, as int13), a `LOW POWER GIVEN UP` error line, and
`/sys/class/sec/tsp/lp_fallback` shows `1 <refusals this screen off> <refusals> <fallbacks>`
(the second field counts refusals in the current screen-off interval and is reset to 0 when the
fallback is taken and at every screen on; the third and fourth are totals since boot). The
next screen on clears it. A broken or flapping IC therefore costs at most two refused suspend
attempts per screen-off; sleep always wins over the gesture. (integration-14 r1, Sol R1-S1: an
accepted attempt no longer resets the count, because another device such as the display may still
abort that suspend; integration-14.md section 2.1.)

### 1.5 Every hardware write

| Target | Write | When | Gate |
|---|---|---|---|
| touch IC RAM | 0x91 flags / UTC / AOD rect, 0x93 notify | probe (flags), gesture commands, LP entry | none (volatile, 4.9 normal path) |
| touch IC RAM | 0x39 gesture mode, 0x9B AOD scan, 0xE4 power mode, 0x62 clear | LP entry/exit, set_aod_rect in LP | none |
| touch IC | 0x92 `02 00` (read address) | get_aod_rect | none |
| PMU 0x60c | (unchanged owner: S3 pinctrl syscore) the touch bit cleared while armed | system sleep in LP | none (S3) |

No PMIC, charger, firmware, NVM or flash access; G-TSP-FW stays closed.

### 1.6 Host test

`tools/testing/crownlte/touch-lp-model-test.sh` (ASan/UBSan, -Werror): 6265012 checks, 0 failures
(r1: 5926248, r0: 4328995). r2: the IC model holds the sponge flags too; commands write them at
once (30 % failing) and up to three commands run before a screen work. r1 extends the IC model with the gesture byte, 0x9B and rect it holds, the storm
mask, gesture commands with their immediate writes, power/wakeup toggles, storm trips/recoveries
and suspend attempts against the decision (bounded refusals, fallback, a broken IC that fails every
write sleeps at the 3rd attempt), and the held home key released by a reset or an LP exit.
`tools/testing/crownlte/hw6-order-check.sh` checks the source structure the model cannot see (S1
lock order, S2 refusal, S5 release, S7 grip order). Each r1 fix reverted fails a test: S1 (flags
ignored), S2 (never refused / never fallback), S3 (policy ignored), S4 (dirty rect ignored), S5
(no release), S6 (storm keeps the wake) in the model; S1 (lock), S5 (driver release), S7 (order)
in the order check (section 5).
E: the plan equals sleep-2's for all 16 states without a gesture; every one of the 256 states gives a
consistent plan; S: 200 runs of 8000 random events (screen, suspend, gesture on/off, IC resets whose
BOOT_COMPLETE stays queued until the IRQ is on) with every IC step and the wake arming failing at
random (also after the power-mode write landed): SENSE_* never reaches an IC in low power, the entry
only from sensing with the IRQ off, the IRQ on only screen-on-and-sensing or in verified low power,
wake only in verified low power, never unsettled without a retry; liveness within 2 applies (sleep-2's
limit kept: a reset with sensing off and the IRQ off is not seen until the screen on); G: every
gesture type in both power states; D: the 4.9 pairing limits. The test found two real orderings,
fixed in the driver: a stale reset event read after an entry (the entry's CLEAR_EVENT_STACK) and a
reset seen in low power while a retry is pending (`mod_delayed_work`). Mutations (each fails the
test): no LP exit before SENSE_OFF, entry with the IRQ on, screen on keeping the wake, no 40 ms
minimum, LPM double tap without KEY_POWER.

### 1.7 Test plan (owner, hw6 trial pack)

1. `dmesg | grep -E "hw6|sec_ts|touch selftest"`: `hw6: sponge library ... SPONGE`, `hw6 selftest:
   touch LP PASS sponge library "N960"...`; `cat /sys/class/sec/tsp/cmd_list` lists `aod_enable`,
   `singletap_enable`, `spay_enable`, `set_aod_rect`, `get_aod_rect`, `set_lowpower_mode`.
2. Lineage Settings -> Display -> Double tap to wake on (the power HAL writes `aod_enable,1`):
   `cat /sys/class/sec/tsp/cmd_result` = `aod_enable,1:OK`. Screen off: dmesg `low power on (screen
   off): flags 0x04`. Double tap the dark screen: the screen comes on (KEY_POWER; `getevent -l` on
   sec_touchscreen shows KEY_POWER 1/0). Repeat 10 times, also after 1 min in deep sleep
   (`cat /sys/power/...` / the sleep-1 `deep cycle` lines show a touch wake reason).
3. Double tap to wake off: screen off shows `sensing off (screen off): SENSE_OFF ok` (int13).
4. Lineage Settings -> gestures (single tap, offered because `cmd_list` lists `singletap_enable`):
   on; screen off; two single taps (< 0.45 s apart) wake (4.9 custom pairing); one tap does not.
5. Screen on with gestures on: normal touch, no stray KEY_POWER; `echo spay_enable,1 >
   /sys/class/sec/tsp/cmd` then an upward swipe from the bottom with the screen off logs `gesture
   type 0` (no Samsung Pay app on Lineage).
6. 30 screen off/on cycles with DT2W on and a few with it toggled while off; then the 109 s
   self-test line (or `touch selftest` again after reboot): `errors 0`, entries = exits (+1 if off),
   `suspends refused 0, fallbacks 0`; `cat /sys/class/sec/tsp/lp_fallback` = `0 0 0 0`.
6b. r1: with DT2W on and the screen off, switch DT2W on/off and Single tap on/off a few times
   (`low power on ... flags` follows each change); `echo disabled > /sys/devices/.../power/wakeup`
   of the touchscreen then screen off: no wake by double tap after 1 min (the next suspend
   disarmed it), `enabled` again: wakes again.
7. Battery: one night with DT2W on vs off (low power draws more than SENSE_OFF, as 4.9).

## 2. Grip SAR fail-safe

- 4.9 (`drivers/sensorhub/brcm/sx9320.c`): at enable it reports the chip's STAT0 state, or release
  when STAT0 cannot be read; when reads keep failing it just stops reporting (the last state stays).
  The hw1 port does the same (release at enable, last state while muted).
- r1 S7: the DT default is read right after the DT parse, before the input device and the sysfs
  files exist (an early enable already reports by it; an early `fail_safe` write is not
  overwritten by the probe).
- Change (`drivers/input/misc/crownlte-sx9320.c`): DT `samsung,grip-fail-safe-grip` (default
  absent = 4.9) and `/sys/class/sensors/grip_sensor/fail_safe` (0644, root: 0 = 4.9, 1 = grip). With
  1: STAT0 unreadable at enable/onoff reports grip; the IRQ muted for failing reads or an nIRQ storm
  (while enabled) reports grip once; setting 1 while muted reports grip now. The next good read
  resyncs (the IRQ work compares STAT0 with the reported state). No register write added.
- RIL/SAR path (for later): `grip_sensor` input events (REL_MISC 1 grip / 2 release) are read by
  the vendor sensors HAL module `sensors.grip.so` (vendor `etc/sensors/hals.conf`); the Samsung RIL
  (`libsec-ril*.so`: `IpcTxMiscEventGripSensorStatus`, `MISC_GRIP_SENSOR_INFO`, `CFG_SAR_DEVICE`)
  forwards a grip state to the modem, which applies its SAR back-off. Who feeds the RIL on Lineage is
  not known (on stock it is Samsung's framework); to check: `logcat -b radio | grep -i grip` while
  gripping, and `dumpsys sensorservice` for the grip sensor. If nothing listens, the fail-safe has no
  effect either way.
- Test: `cat fail_safe` (0); `echo 1 > fail_safe`; grip / release still report normally; with the
  sensor enabled, a failing chip (not testable without a fault) would log `fail-safe, reporting grip`.

## 3. Audio: abox debug files (not done)

What the HAL names (audio-a5b.md section 9): `/sys/devices/platform/17c50000.abox//0.abox_debug/`
with the 4.9 bin attributes `calliope_sram` (the SRAM, read only while the DSP is in use, else
zeros), `calliope_dram` (`DRAM_FIRMWARE_SIZE` 18 MiB) and `calliope_iva` (512 KiB), the `gpr`
register dump, `/sys/kernel/debug/abox/` (log files, `dump_auto_*`) and `/dev/snd/hwC0D%d` (MMAP fd
ioctl). Only `proxy_fw_dump` reads them (a crash/dumpsys copy to `/data/vendor/log/abox`); nothing on
the start or stream path. Design for the next round: a child platform device `abox_debug` under the
A2 abox node with the three bin attributes served by `exynos9810_abox_svc_fw_read()` (read only, the
A2 service's own windows; zeros when the service is not up), `gpr` through
`exynos9810_abox_svc_sfr_read()`, and the debugfs directory with read-only log views. That is new A2
client code (its own review), not a read-only switch, so it was left out of hw6.

## 4. Build

- W=1 0/0: `sec_ts_y771.c`, `crownlte-sx9320.c`, `exynos9810-sleep.c`. Image 251e4c95 (0 warnings;
  a second make compiles nothing); S2 guard pass; `crownlte-hw6.config` = int13's, stable.
  r1: Image e3fa4754, same checks; DTBs unchanged (r1 changes no DT). r2: Image d03df47f, same
  checks, DTBs unchanged.
- DTBs: trial `exynos9810-crownlte-romram-v23a-hw6` 2c70a084, daily `exynos9810-crownlte-hw6`
  d800a2b4 (= int13 + `exynos9810-crownlte-hw6-touch-lp.dtsi`); the int13 DTBs (trial, daily, -rtc,
  -nfcbl) rebuilt byte-identical.
- Host tests: the int13 set, all pass, plus `touch-lp-model-test.sh` (1.6).
- Pack `rom-ram/pack-romram-hw6`, PC `trial-romram-20261104\hw6\`. r1: `rom-ram/pack-romram-hw6-r1`,
  PC `trial-romram-20261104\hw6-r1\`. r2: `rom-ram/pack-romram-hw6-r2`, PC `trial-romram-20261104\hw6-r2\`.

## 5. r1 (Sol R1 on b8bec5972)

| # | Finding | Fix |
|---|---|---|
| S1 | entry used a flags snapshot a command could overtake; flag changes ignored once in low power | commands run under `screen_lock` (`sec_ts_cmd_execute()`); the model tracks wanted vs applied flags, 0x9B and rect; a mismatch re-enters (with a verified exit) or syncs (`sec_ts_lp_enter()`, `sec_ts_lp_sync()`) |
| S2 | suspend went on with a failed entry / wake (retry frozen) | `sec_ts_pm_suspend()` + `e9810_tlp_suspend_decide()`: refuse up to 2 times, then the fallback (SENSE_OFF, wake off, loud log, sysfs `lp_fallback`) until the screen on (1.4b) |
| S3 | wake_on set without arming; policy never reconciled | `wake_on` = armed; the plan arms/disarms against `device_may_wakeup()` at every apply, every suspend included |
| S4 | a failed rect restore was dropped | `rect_dirty` kept until a write + notify succeeds (LP_SYNC); every entry with AOD writes the rect (its failure fails the entry; covers resets nobody saw); commands leave it dirty on failure |
| S5 | a held KEY_HOMEPAGE could stay pressed | `sec_ts_release_all()` releases it (`e9810_gesture_release()`) |
| S6 | the storm mask was invisible to the LP state; wake stayed armed | the mask is in the state: wake disarmed at once, bounded recovery (`sec_ts_storm_work()`), the suspend counts it as not established |
| S7 | grip DT policy set after sysfs/input existed | read right after the DT parse |

## 6. r2 (Sol R2 on 67489fc5d; R1 S2-S7 resolved)

| # | Finding | Fix |
|---|---|---|
| R2-S1 | a command's immediate sponge flag write (or its failure, or several commands before the screen work) could leave the IC's sponge flags different from the recorded `ic_flags` while both equal the wanted flags | before every command-side flag write the applied flags are marked stale (`E9810_LP_FLAGS_STALE`, `e9810_tlp_flags_written()` in `sec_ts_lp_flag()`): low power is no longer current, so the plan exits and re-enters (verified) with the wanted settings, and the suspend check waits for that. Chosen over deferring the writes in low power: the write stays immediate and the HALs see the same OK/NG as 4.9. Model: sponge flags held by the IC, commands writing them at once (failing at random), up to three commands per apply; mutation `R2-S1-write-not-stale` and the order check (driver line removed) both fail when reverted. |
