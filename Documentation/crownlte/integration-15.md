# crownlte integration 15: hardware owner gates open for testing

Branch `crownlte-integration-15` from int14 `f7647c1e7` (r6 + its doc nit), worktree
`/mnt/ssd/int15` on gekko. Build only; nothing here has run on the phone.

**Owner decision 2026-11-16:** open **G-HAPTIC**, **G-LED**, **G-SD** and **G-OTG + G-USBC-IRQ**
for testing. Each gate goes through its own trial pack, a Sol review and an attended fail-safe
hardware test (RUN-SHEET section "int15") before it reaches the daily DTB. **The daily DTB stays
exactly int14 r6's** (`exynos9810-crownlte-int14`, rebuilt byte-identical from this tree,
`50db2a14...`). G-NFC-FW, G-NFC-PWR, G-CHG-MODE and G-PD-FW stay closed. The charger gates
(G-CHG-CURRENT/CV) are a separate track, branch `crownlte-chg-49` from f7647c1e7; int15 does not
touch the charging logic of `max77705-ro-battery.c` (section 4 lists the one lock it adds).

## 1. Commits

| Commit | Area | Subject |
|---|---|---|
| `a41ef37b3` | G-OTG/G-USBC-IRQ | soc: samsung: exynos9810-max77705-muic: int15 G-OTG/G-USBC-IRQ 4.9 parity |
| `ca88ff497` | DT (G-OTG) | arm64: dts: crownlte int15: G-OTG self-test switch, armed dtsi for the trial |
| `352c44d0f` | G-HAPTIC (PWM) | pwm: samsung: crownlte 4.9 timer init and int15 register read-back |
| `c3f169fbd` | G-HAPTIC/G-LED | soc: samsung: crownlte-max77705-pmic: int15 4.9 parity and trial self-tests |
| `b40c09867` | DT (G-HAPTIC/G-LED) | arm64: dts: crownlte: int15 G-HAPTIC and G-LED armed separately, self-test switches |
| `c69e31f57` | G-SD | regulator/acpm_mfd: crownlte G-SD: 4.9 rail values (LDO2 2.8 V), trial self-test |
| `460661b01` | G-SD (host) | mmc: dw_mmc(-exynos): crownlte Exynos9810 microSD host as 4.9 |
| `8f5f72f36` | DT (G-SD) | arm64: dts: crownlte int15: G-SD rail self-test switch, armed dtsi values |
| `cb2223a94` | battery (lock only, R1) | power: supply: max77705-ro-battery: take the shared CNFG_00 lock (int15 R1) |
| `c6a52710a` | G-SD (closed-gate hold) | regulator: crownlte-acpm-sd: G-SD closed keeps int14 r6's SD behaviour |
| `050ca6067` | G-HAPTIC (touch home key) | input: sec_ts_y771: 4.9 AOD home-key haptic through the MAX77705 owner |
| `70d8056f6` | DT (trial DTBs) | arm64: dts: crownlte: integration 15 trial DTBs (G-HAPTIC, G-LED, G-SD, G-OTG + G-USBC-IRQ open for testing) |
| `d914656cf` | G-USBC-IRQ (event hook) | soc: samsung: exynos9810-max77705-muic: int15 USB-C event hook for one consumer |
| `1c98c8792` | docs | Documentation: crownlte: int15 corrections to hardware-3 (G-SD) and the hardware survey (G-HAPTIC, G-LED) |
| `1c98c8792` | docs | Documentation: crownlte: int15 corrections to hardware-3 (G-SD) and the hardware survey (G-HAPTIC, G-LED) |
| `dd8a5c3d4` | docs | Documentation: crownlte: integration 15 (hardware owner gates open for testing) |
| `fe11ae8bd` | fix round 1: S2, S4, S5 (haptic/LED) | soc: samsung: crownlte-max77705-pmic: int15 s1 home-key drive, self-test FAIL blocks, host model |
| `8775e61c8` | fix round 1: S1 (SD host) | mmc: dw_mmc: crownlte 9810: no 1.8 V power-up without CMD11 (int15 s1) |
| `88ea82000` | fix round 1: S4 (SD) | regulator: crownlte-acpm-sd: a failed trial self-test blocks the rails (int15 s1) |
| `2c45276dc` | fix round 1: S5 (SD) | tools/testing/crownlte: G-SD power model on the real provider and MMC code (int15 s1) |
| `f9c344c04` | fix round 1: S3, S4, S5 (OTG) | soc: samsung: exynos9810-max77705-muic: int15 s1, hook generation and self-test FAIL block |
| `d465f5e35` | fix round 1: chg-49 R2-S7 | soc: samsung: exynos9810-max77705-muic: int15 s1b, CNFG_02 under the shared CHG_CNFG lock |
| (fix round 1 docs) | docs | integration-15.md sections 2, 5, 8, 10, 11; power-gates.md |
| `12bf73426`, `88f290651` | fix round 2: S6 (SD) | regulator: crownlte-acpm-sd: a self-test FAIL switches found-on rails off; sd-power-model: rails found on at boot |
| `ec5f4bfbb` | fix round 2: S7, S6 (haptic/LED) | soc: samsung: crownlte-max77705-pmic: int15 s2 no enable over a failed config, found-active cleanup |
| `203232a57` | fix round 2: S6 (OTG) | soc: samsung: exynos9810-max77705-muic: int15 s2, switch off a boost found on |
| (fix round 2 docs) | docs | integration-15.md sections 1, 8, 12 |
| `a571f697f` | fix round 3: S9 (OTG), gate state API | soc: samsung: exynos9810-max77705-muic: int15 s3, an unresolved boost check is protected; G-OTG gate state |
| `57019d2f7`, `b270d7992`, `7f6a92689` | fix round 3: S10 (SD), closed-gate SD warning | regulator: crownlte-acpm-sd: never vqmmc on with vmmc off; closed-gate found-on warning; mmc: dw_mmc: crownlte 9810: power off the I/O rail first; sd-power-model: rail dependency on every path |
| `a0b62b289` | fix round 3: closed-gate boost warning | power: supply: max77705-ro-battery: log a boost found on with G-OTG closed (int15 s3) |
| (fix round 3 docs) | docs | integration-15.md sections 1, 3, 8, 13 |
| `1082c83e7` | fix round 4: S13 (battery) | power: supply: max77705-ro-battery: closed-gate boost warning once per boot (int15 s4) |
| `41a3be678`, `30b1a19c4`, `54ee03f36` | fix round 4: S11, S12 comments, S13 (SD) | mmc: dw_mmc: crownlte 9810: rails off only after a confirmed clock stop; regulator: crownlte-acpm-sd: closed-gate warning strictly once per boot; sd-power-model: real clock stop, once-per-boot warning |
| `9f486c762`, `3518cc857` | fix round 4: owner S9 policy | soc: samsung: exynos9810-max77705-muic: int15 s4, backoff, summary line and otg_boost_state; document otg_boost_state |
| (fix round 4 docs) | docs | integration-15.md sections 1, 2.3 (S10 row), 8, 9 (facts and assumptions, G-SD promotion criteria), 14 |
| `73db1482d`, `af50f66f9` | fix round 5: S14, S15 (SD) | mmc: dw_mmc(-exynos): crownlte 9810: latch an incomplete card power off; sd-power-model: pending power off |
| (fix round 5 docs) | docs | integration-15.md sections 1, 8, 9 (criterion 6), 15 |
| `4a3e97f82`, `058e218ab` | fix round 6: the latch replaced (owner decision on Sol R6) | mmc: dw_mmc(-exynos): crownlte 9810: forced safe-order power off, minimum off time; sd-power-model: forced power off, minimum off time |
| `f8475cc47` | fix round 6: CHG-on input re-check (chg-49 Sol R4) | power: supply: max77705-ro-battery: re-check the input right before CHG on |
| (fix round 6 docs) | docs | integration-15.md sections 1, 4, 8, 9, 16 |

How the work was done: three agents audited and fixed one area each in this tree (haptic + LED,
SD, OTG + USB-C interrupt), with strict file ownership and a shared make/git lock; the
integrator applied their cross-file requests (the battery lock R1, the touch home-key call), held
the SD host on a closed gate, wrote the trial DTBs, built, tested and packed. The full audit
tables (every 4.9 behaviour with 4.9 file:line against 6.12 file:line and a verdict: 51 rows
haptic/LED, 48 OTG, the SD table) are summarised below; the notes are on gekko in
`/mnt/ssd/int15-notes/{hl,sd,otg}-audit.md`.

## 2. 4.9 parity: gaps found and fixed

### 2.1 G-HAPTIC (`crownlte-max77705-pmic.c`, `pwm-samsung.c`, `sec_ts_y771.c`)

| Gap (4.9 reference) | 6.12 before | int15 |
|---|---|---|
| run/stop registers (`max77705_haptic.c:73-85`) | only MOTOR_EN set/cleared | MCONFIG LRA+EN in one write; a stop clears both |
| init order (`max77705_haptic.c:87-112`) | one combined write | BIASEN, LRA, DIVIDER as three writes |
| hub motor callback (`sec_haptic.c:73-85`) | before the register write; intensity 0 reported as a run | after the register write; intensity 0 reports "motor off" |
| PWM stop (`sec_haptic.c` config-then-disable) | disable only | period/2 duty written, then the PWM disabled |
| timer expiry (`sec_haptic.c:191-222`) | partial stop | the full stop path |
| sysfs parsing `enable`/`intensity` | own parser | `kstrtoint`, -EINVAL on error, as 4.9 |
| `force_touch_intensity`, `multi_freq` (7 DT period/duty pairs, normal and overdrive ratios), `haptic_engine` packets, `/sys/class/sec/motor` `duty`/`period` (`sec_haptic.c:224-460`) | not ported | ported |
| AOD force-touch home-key click (`sec_ts.c:1456-1471`, `sec_haptic.c:610-658`) | not called | `crownlte_max77705_haptic_homekey()`, called by the touch driver for a low-power force event; -ENODEV (no hardware) while G-HAPTIC is closed. **Fix round 1 (Sol R1-S2), deliberate deviation from 4.9:** 4.9 set MOTOR_EN without touching the PWM at any intensity (the stopped PWM = full drive in one direction); the click now runs the normal run path: the PWM at the duty 4.9's normal path uses for the current vibrator intensity, then MOTOR_EN for 7 ms, then the normal stop; intensity 0 = no drive (EN never set); a PWM or register failure stops through the normal stop. `force_touch_intensity` stays display-only as in 4.9 (only printed there) |
| motor-boost pin power-down state (DT49 `:2393-2402`) | unset | output 0, no pull in SoC power-down (haptic-armed dtsi only) |
| PWM prescaler/divider reset at probe, prescaler at resume (`pwm-samsung.c:691-698, 800`) | not done | done with the new DT flag `samsung,tcfg-init` (haptic-armed dtsi only) |

Kept different on purpose (stricter or safer than 4.9): EN cleared first at probe and the
quarantine/retry fail-safe; an intensity-0 run drives the neutral 50 % PWM (4.9 left the PWM
stopped, which the hw1 analysis calls full drive in one direction); suspend and shutdown stop the
motor; a negative `enable` is refused (4.9: a ~71 min run); packet times clamped to
`max_timeout`; signed maths for negative packet intensities (4.9's unsigned maths produced a duty
above the period); packet ratio starts at `normal_ratio`; `period` below 10000 ns refused; I2C
failures return -EIO (both HALs ignore it); the PWM tick maths is one tick off 4.9 (0.08 % in
frequency) to keep the neutral exactly 50 %.

### 2.2 G-LED (`crownlte-max77705-pmic.c`)

| Gap (4.9 `leds-max77705-rgb.c`) | int15 |
|---|---|
| `led_r/g/b`: colour ratio applied before the 0xff clamp | fixed (was after) |
| `led_lowpower`: any u8, low power only for 1 | fixed |
| `led_device_type` read as u8 | fixed |
| `led_pattern 0` does not reload the current | fixed |
| parse errors return the byte count | fixed |
| `led_blink`: signed `%5d` times; show checks each colour's enable bits and current | fixed |
| sysfs modes 0660/0220 | fixed |
| shutdown always turns the LED off (`:1066-1084`) | fixed (only acts with G-LED open: no LED object otherwise) |

Not ported: `/sys/class/leds/led_*` (needs `CONFIG_NEW_LEDS`/`LEDS_CLASS`, no consumer: the
Lineage light HAL writes only `/sys/class/sec/led/led_blink`); an owner decision if wanted.

### 2.3 G-SD (`crownlte-acpm-sd.c`, `acpm_mfd.c/.h`, `acpm_mfd_rail.h`, `dw_mmc.c`, `dw_mmc-exynos.c`)

**Main findings:**
1. **4.9 never set vqmmc (LDO2, 0x4A) to 3.3 V.** For 3.3 V signalling the 4.9 mmc core asks for
   2.7..3.1 V near vmmc first (`core.c:1626-1649`), which is vsel **0x28 (2.8 V)**; 0x00 (1.8 V)
   only for UHS. The hw3 policy allowed 0x3c (3.3 V) instead: now 0x28/0x00 only
   (`sd-rail-policy-test` recomputes both choices: 0x28/0x28/0x00 for 4.9 and 6.12; the old 0x3c
   design fails it).
2. **The SD stack never came up on hardware.** Every logged trial boot shows
   `vqmmc: failed to get the current voltage: -22`: the provider probe failed at registration
   (6.12 `apply_uV` needs the current voltage). Fixed (registration without `apply_uV`; an unknown
   state stays refused by every operation) - **but only with G-SD open**, see section 3.

| Gap (4.9) | int15 |
|---|---|
| vqmmc value (above) | 0x28/0x00 (`acpm_mfd_rail.h`, `acpm_mfd.c`, provider) |
| voltage ramp (DT49: 12000 uV/us, rising only; 84 us for 1.8 -> 2.8 V) | `set_voltage_time_sel` |
| "on" rate limit: 20 per 60 s shared by both rails could refuse a power-up on resume and lose the card | 60 per rail per 60 s (the integration-8 codec values; a reviewed hw3 value changed: Sol to confirm) |
| ACPM channel request leaked on read/write error paths (4.9 has the same bug) | released on every path |
| signal-voltage switch order: 10 ms settle before every vqmmc change; before 1.8 V a controller reset and up to 10 x 10 ms wait for DAT0 release | as 4.9 (`dw_mmc.c`) |
| vqmmc enabled while vmmc is off | never (stricter than 4.9) |
| slot power-up at boot without a card | none (`MMC_CAP2_NO_PRESCAN_POWERUP`, as 4.9) |
| host caps: without an `mshc` alias the eMMC channel's 8-bit and 1.8 V DDR caps were applied (an MMC card would have been switched to 1.8 V) | channel 2 caps as 4.9: CMD23 + MMC high speed |
| card-detect interrupt wakes the phone | as 4.9 |

Already as 4.9 (re-checked): suspend (rails off), resume, shutdown, remove, power cycle, the 200 ms
card-detect debounce, the -ECANCELED ownership rule. Deliberately not ported: the in-flight
request abort of 4.9 `card_work` (6.12 ends the request with its controller timeouts and refuses
new commands: same outcome), `DETECT_ON_ERR` (gone in 6.12), `skip-init-mmc-scan` (a card present
at boot is still found); HWACG, QoS/SSC/tuning extras and `/sys/class/sec/sdcard` are a later
dw_mmc stage, not rail-related.

### 2.4 G-OTG + G-USBC-IRQ (`exynos9810-max77705-muic.c`)

| Gap | int15 |
|---|---|
| **CNFG_00 race with the battery monitor**: the boost's OTG\|BOOST read-modify-write and the battery's G-CHG-RESTART CHG off/on run under different locks on the same I2C adapter and can drop each other's bit | a shared leaf lock `exynos9810_max77705_chg_cnfg00_lock()` held by both from the CNFG_00 read to the read-back (section 4); from fix round 1 (chg-49 Sol R2-S7) the **shared CHG_CNFG lock (CNFG_00, CNFG_02)**: every CNFG_02[7:6] OTG_ILIM RMW holds it too, bits 5:0 preserved |
| **system sleep with the boost on**: a plain `echo mem` ignores wakeup sources, and the otg-host veto only turns deep into s2idle, where the charger watch stops | `.prepare` returns -EBUSY while VBUS is on; no session starts between `.prepare` and `.complete`; `.complete` polls at once (G-OTG open only) |
| **water**: 4.9 refuses the whole attach when CC_STATUS1 ConnStat reports water (`max77705_cc.c:196-200, 817-820`) | no boost starts while the port is wet and a running one is switched off; back when dry, not a latch (G-OTG open only; the 4.9 host-role block and D+/D- open on water would change closed-gate behaviour: not done) |
| CPU cap removed before the field restore | after it, as 4.9 (`max77705_charger.c:951-962`) |

Not ported, with the reason: CHG_INT_MASK 0xB1 writes (no charger interrupt consumer);
`must_block_host`/mpsm (no Samsung userspace policy); the PASS1 dummy-read clear (the interrupt is
refused on PASS1 instead); the 4.9 shutdown charger writes (CNFG_00 = 0x04, CNFG_09/10/12) and
CHGINSEL at sink / PR_Swap (`max77705_cc.c:639-645`, `max77705_pd.c:539-549`): charger mode,
G-CHG-MODE (information for the owner: 4.9 runs an OTG session with CHG cleared, mode 0x0e; 6.12
keeps CHG as SBoot set it, 0x0f); LPM (does not exist in 6.12).

**Charger watchdog during OTG:** neither kernel kicks it during a session (4.9: the OTG cable sets
DISCHARGING and `sec_bat_voltage_check()` returns early, `sec_battery.c:1463-1467`; 6.12: no input,
and CNFG_00 differs from its probe value), so it expires in long sessions in both; 4.9 sessions
survive it. Whether an expiry with CHG set (6.12) drops the boost is checked attended (RUN-SHEET
int15-otg step 4); if it did, the lost-boost watch latches it within 100 ms (safe, VBUS back at
the next attach).

### 2.5 G-USBC-IRQ: the MCU event hook for a later charger consumer (d914656cf)

Coordination with `crownlte-chg-49`: 4.9's AFC/QC/PD fast-charge negotiation runs through the
MAX77705 USB-C MCU command results (UIC_INT APCmdResI, bit 7: 4.9 `include/linux/ccic/max77705.h:104`,
`drivers/mfd/max77705-irq.c:83`) and the PD messages, the latches the USB-C owner reads. int15
builds a hook so that work can attach later without a second poller; **no charger logic, no
HV/AFC/PDO request, and no consumer in int15.**

- API (`include/linux/soc/samsung/exynos9810-max77705-muic.h`):
  `exynos9810_max77705_usbc_register(const struct exynos9810_max77705_usbc_consumer *)` /
  `_unregister()`; one consumer at a time (-EBUSY), -EINVAL without a callback, -ENODEV without
  the driver. The consumer gives `event(ev, data)`, `data` and `bool cmd_irq`.
- Event: one per USB-C poll whose four latch reads saw anything: UIC_INT/CC_INT/PD_INT/VDM_INT as
  read, a `failed` mask, `pd_msg` (PD_STATUS0 when PDMsgI was latched, else -1), and when
  APCmdResI was latched `cmd_len`/`cmd_result[32]` = the result window AP_DATAIN0 0x51..0x70 (4.9
  reads at most 32: `max77705_usbc.c:1534-1548`, `mfd/max77705.c:100-107`); `cmd_result[0]` is
  the opcode echo (the owner's own CONTROL1 path switch, 0x06, produces results too); `dropped`.
- Context: process context (the poll work or the threaded IRQ), no owner lock held: collected
  under the USB-C lock, queued (8 deep) under a spinlock, dispatched after the unlock under a
  separate dispatch mutex; the callback may sleep and may register/unregister (the dispatching
  task is recognised); unregister from elsewhere waits for a running callback.
- `cmd_irq`: UIC_INT_M APCmdResI is unmasked only while a consumer asks for it, G-USBC-IRQ is armed
  and its interrupt is serving; saved before the first write, read back after every write,
  pending until restored exactly at unregister, storm fallback, remove and shutdown. Without it,
  results arrive at the poll period.
- **No consumer = no change:** the host model hashes every I2C transfer, poll time and log line;
  the trace equals the 70d8056f6 driver over 19 scenarios + 20000 storms (owner path
  `d1154c5c797ffdde`, 120005031 transfers; raw path `ae2d8650013b0b4d`). The only always-present
  change: `muic_set_path()` takes the new command lock (uncontended, no transfer or timing change).
- Model: 4 hook scenarios (`hook_poll`, `hook_reentry`, `hook_trace`, `hook_irq`) + 20000 hook
  storms PASS on both paths: 1111829 events, 178819 command results, 178762 PD messages, each
  result delivered exactly once with every byte checked; unregister during dispatch,
  re-entry, mask restore at unregister/storm/remove/shutdown, PASS1, gate closed, late 0x66 owner.

**Shared charger register fields (agreed with chg-49, chg-49 Sol R2-S7):** every read-modify-write
of a shared CHG_CNFG register holds the **shared CHG_CNFG lock (CNFG_00, CNFG_02)**
(`exynos9810_max77705_chg_cnfg00_lock()`/`_unlock()`, the names kept), from the read through the
read-back, the byte computed from a read under the lock:

| Register | Bits | Owner |
|---|---|---|
| CNFG_00 0xB7 | mode bits (OTG bit 1, BOOST bit 3, the rest of the mode field) | the OTG side (G-OTG) / G-CHG-MODE |
| CNFG_00 0xB7 | CHG bit 0 | the battery monitor: G-CHG-RESTART restart and the safety stop |
| CNFG_02 0xB9 | 7:6 OTG_ILIM | the OTG side (set to 01 = 900 mA for a session, the snapshot field restored after; never the snapshot's 5:0) |
| CNFG_02 0xB9 | 5:0 charge current | the charger side (chg-49); never compared or written by int15 |

chg-49 treats CNFG_02[7:6] as OTG-owned and never compares or writes it; int15 never writes
CNFG_02[5:0], so no transition state is exported. CNFG_08 FSW (1:0) and CNFG_12 DISKIP (0) are
OTG-only (field snapshot and field restore), outside the lock. The typec model checks every
interleaving of the OTG steps (on, off/restore, teardown, error undo, pending-restore retry)
against a charger-side CNFG_02[5:0] RMW (before, at each CNFG_02 read, after): no lost update in
any order; without the lock it fails.

**Latch and register ownership (for the chg-49 HV work):** the USB-C driver
(`exynos9810-max77705-muic.c`, I2C 0x25) is the only reader and writer of these; a consumer never
touches them and gets them as events:

| Registers | Owner use |
|---|---|
| UIC_INT 0x02, CC_INT 0x03, PD_INT 0x04, VDM_INT 0x05 (clear-on-read) | read every USB-C poll (`tc_poll()`: the poll work or the threaded G-USBC-IRQ handler); the path switch reads them only in its probe, before the USB-C part exists (that probe read also clears the probe-time CONTROL1 result) |
| CC_STATUS0/1 0x0a/0x0b, PD_STATUS0/1 0x0c/0x0d, BC_STATUS 0x08 | read by the poll (BC_STATUS also by the path-switch poll and the sleep arbiter) |
| AP_DATAOUT0 0x21 .. AP_DATAOUT32 0x41, AP_DATAIN0 0x51.. | the command channel: the path switch's CONTROL1 and, with a consumer, the result-window read, both under the owner's command lock |
| UIC_INT_M 0x0e, CC_INT_M 0x0f, PD_INT_M 0x10, VDM_INT_M 0x11, top INTSRC_MASK 0x66:0x23 | written only by the owner (G-USBC-IRQ); a consumer may ask for UIC_INT_M APCmdResI only |

A later command-submit API for the HV work (not in int15) must go through the owner: the same
command lock as `muic_set_path()`, an opcode allow-list behind a new charger owner gate, and the
result matched by its opcode echo.

## 3. The daily kernel with the gates closed

The daily DTB is unchanged; the kernel is shared, so every change must be inert with the gates
closed:
- haptic/LED: no `haptic`/`rgb` object exists without the gate property, so no write, no new
  sysfs, no new log line; `crownlte_max77705_haptic_homekey()` returns -ENODEV; the PWM node stays
  disabled (`samsung,tcfg-init` only in the haptic-armed dtsi).
- OTG/USB-C: no new read, write, log line or poll timing with G-OTG/G-USBC-IRQ closed (checked by
  the host model after every poll); the shared CHG_CNFG lock (CNFG_00, CNFG_02) is only taken
  around writes that need an open gate.
- **SD (integrator decision):** c69e31f57 fixed the provider probe, which would have made the
  microSD host come up for the first time in the daily (new SoC/pinctrl writes, card-detect wake,
  a card used on boot-firmware rails), untested on hardware. c6a52710a keeps int14 r6's behaviour:
  with G-SD closed the rails are not registered, the host stays deferred, no SD stack (the hw3
  read-only self-test line is still printed, plus `G-SD closed: rails not registered, no SD host`).
  With G-SD open the fixed registration runs. The owner can reverse this after the int15-sd test.
- battery: the CNFG_00 lock only (section 4); touch: one call that is a no-op without G-HAPTIC.
- **Closed-gate leftovers (fix round 3, Sol R3 recommendation adopted by the owner):** log-only,
  once-per-boot warnings in the existing read-only monitors, no write and no new read:
  `G-OTG closed: VBUS boost found on (CNFG_00 xx, OTG|BOOST xx): left unchanged: gate closed`
  (battery monitor, from the CNFG_00 its sample already reads, when the USB-C owner reports G-OTG
  closed through `exynos9810_max77705_otg_gate_state()`), and `G-SD closed: SD rails found powered
  at boot (L31CTRL(0x68)=.. vmmc .., L2CTRL1(0x4a)=.. vqmmc ..): left unchanged: gate closed` (SD
  provider probe, from its two existing reads). These are the only daily changes of fix round 3, and
  only when the boot firmware left the hardware on.

## 4. Cross-driver: the battery monitor (request R1)

`max77705-ro-battery.c` (G-CHG-RESTART open since int14 r4) writes CNFG_00 CHG off/on in
`mx_chg_restart()` and `mx_chg_on_owed()`; the boost writes CNFG_00 OTG\|BOOST. cb2223a94 adds only
`exynos9810_max77705_chg_cnfg00_lock()`/`_unlock()` around those two sequences (from the CNFG_00
read to its read-back), no charging decision, value, register or order change; with
G-CHG-RESTART closed those functions return before any CNFG_00 access. Lock order: battery
`m->lock` -> CNFG_00 lock, USB-C `t->lock` -> CNFG_00 lock; nothing is taken inside it but the I2C
adapter lock. kick49-test stubs abort on nesting, an unheld release, a CNFG_00 write without the
lock or a lock still held at the end of a poll; two new kick49 mutants drop it; the typec model's
`cnfg00` scenario fails without the battery side (`MODEL_BAT_NOLOCK=1`). **For the chg-49 track:**
keep these two lock pairs when that branch changes the same functions.

**Fix round 6 (chg-49 Sol R4): the CHG-on input re-check.** `mx_chg_restart_on()`, the locked
CHG-on write every caller goes through, re-reads INT_OK and DETAILS_00 under the shared CHG_CNFG
lock right before the write (the sample's rule: CHGIN_OK and CHGIN_DTLS valid, or WCIN_OK and
WCIN_DTLS valid). No valid input or a failed re-read: CHG stays off and the CHG-on stays owed. It
covers the immediate restart (timer, watchdog, 4.9 recharge) and the owed CHG-on (retry and
attach) and, merged with chg-49 fix round 6, the unbind/shutdown CHG-on, which runs only after an
authorized last poll (as 4.9; otherwise CHG stays cleared, so no restoration flag is left). For
chg-49: keep the re-check inside the locked write when that branch changes these functions.

## 5. Trial self-tests (DT switch, trial DTBs only)

| Gate | Switch (node) | What it does | PASS line |
|---|---|---|---|
| G-HAPTIC | `samsung,haptic-selftest` (`haptic`) | at probe, before sysfs: an intensity-0 run through the normal run path, read back MCONFIG EN/LRA/DIVIDER, MAINCTRL1 BIASEN, PWM timer 1 (duty exactly period/2, running); the stop path: EN+LRA off, PWM stopped at period/2; init restored. No run above 0. | `int15 selftest: haptic PASS intensity0-run: EN+LRA+DIV on, BIASEN, PWM 642/1284 ticks running; stop: EN+LRA off, PWM stopped at 642/1284; init restored mconfig=0x..` |
| G-LED | `samsung,led-selftest` (`rgb`) | at probe: a blink state (blue, lowest current, a few ms), every register read back; off: LEDEN/LEDRMP/LEDBLNK read back 0; LED3BRT restored | `int15 selftest: led PASS blink: LEDEN=0x80 LED3BRT=0x01 LEDBLNK=0x41; off: LEDEN=0x00 ...` |
| G-SD | `samsung,sd-rail-selftest` (`/sd-rails`) | in the provider probe, before the rails are registered (no card can be disturbed): every non-4.9 vsel on both rails, modes 01/10 and full-register writes must be refused with no PMIC write (registers read before/after); the exact request for each rail's state accepted with read-back (gate open) or refused (closed); read-only `rail_regs` sysfs | `int15 selftest: sd-rail PASS gate G-SD OPEN: refused 134/134 with no write ..., accepted 3/3 with read-back, ...` |
| G-OTG + G-USBC-IRQ | `samsung,otg-selftest` (`muic@25`) | from the first USB-C poll, waits at most 10 s for the 0x66 owner: never turns the boost on, writes nothing; reads CNFG_00 (OTG\|BOOST clear), CNFG_02/08/12, runs the off/restore path (0 writes when off), reads back every mask G-USBC-IRQ wrote, the water state | `int15 selftest: otg PASS boost off (CNFG_00=xx), ... (0 writes), G-OTG OPEN, G-USBC-IRQ OPEN CC_INT_M=xx PD_INT_M=xx INTSRC_MASK=xx (saved ...), port dry, hw4 writes N` |

A FAIL prints `... FAIL step=<x> reg=.. want=.. got=..` (+ detail lines) and, **from fix round 1
(Sol R1-S4), blocks that gate for the boot** while cleanup still runs: haptic/LED `self-test failed:
blocked for this boot` (MOTOR_EN and LED enables refused at their only write points, no sysfs,
motor stopped and LED off, the EN-off retry and the suspend refusal kept while owed); SD `rails
not registered this boot, no SD host`; OTG `VBUS boost and G-USBC-IRQ blocked for this boot`
(no boost, interrupt off, masks restored; roles, the safe state, teardown and the path switch keep
working). A switch with its gate closed prints `SKIP`; no switch, nothing new.

## 6. DTBs

| DTB | Composition | sha256 |
|---|---|---|
| `exynos9810-crownlte-int14` (daily, **unchanged**) | int14 r6 | `50db2a14882c156593b3996ea839f8d3f181c01f389acdefb78cfec47ed948a2` (byte-identical to r6) |
| `romram-v23a-int14` (base trial, unchanged) | int14 r6 trial | `17650d5aba5fb1748e853b79775c317fbbd8254c8828e14de8b1afbd2e61fde7` (byte-identical) |
| `romram-v23a-int15-gates` | base + all four armed + all four self-test dtsi | `767e1918ae7f1799152cca53a81f5f1d86889d6a1757906eb54ed6d3b17bdd78` |
| `romram-v23a-int15-haptic` | base + `hw1-haptic-armed` + `int15-haptic-selftest` | `1bae75489da92478d1e55eb771f3e9e6374f6d968170df57fbc7674edf269cf7` |
| `romram-v23a-int15-led` | base + `hw1-led-armed` + `int15-led-selftest` | `68287dee43f7f4662c2e04c14333fabe1dcf10d4b4c313e01dc2ee376833812a` |
| `romram-v23a-int15-sd` | base + `hw3-sd-armed` + `int15-sd-selftest` | `ec86f59b416db536bf70a3ce0edce1aa9d8a1ade0edc28d35efe27cb1214f03e` |
| `romram-v23a-int15-otg` | base + `hw4-usb-armed` + `int15-otg-selftest` | `92d8fd66921097250bf1e628416a603221b25adfacaec301ba81f4ea45b86422` |

`/mnt/ssd/int15-tools/i15check.py` (phandle-aware, i14check's tree): each single DTB adds exactly
its own delta (haptic 6 properties: PWM status and `tcfg-init`, motor-boost pin power-down,
gate, switch; LED 2; SD 5: gate, switch, `no-1-8-v` deleted, SDR50/SDR104; OTG 12: the gpa1-6
pin group, interrupt and pinctrl, both gates, switch, and two phandle renumberings,
`nfc@27/samsung,nfc-expander` and `pmic@66/pwms`, which resolve to the same nodes); int15-gates =
the union of the four, no overlap, no conflict; the gate scan finds exactly the intended gates +
G-CHG-RESTART in each; self-test switches only where intended. dt-bus-check: 7 DTBs, 0 findings;
dtc warnings as int14 (33 each with this count).

| Gate | daily | int14 trial | int15-haptic | -led | -sd | -otg | -gates |
|---|---|---|---|---|---|---|---|
| G-HAPTIC | closed | closed | **open** | closed | closed | closed | **open** |
| G-LED | closed | closed | closed | **open** | closed | closed | **open** |
| G-SD | closed | closed | closed | closed | **open** | closed | **open** |
| G-OTG, G-USBC-IRQ | closed | closed | closed | closed | closed | **open** | **open** |
| G-CHG-RESTART | open | open | open | open | open | open | open |
| G-NFC-BL | open (r6) | closed | closed | closed | closed | closed | closed |
| G-NFC-FW, G-NFC-PWR, G-CHG-MODE, G-PD-FW, S-RTC | closed | closed | closed | closed | closed | closed | closed |

## 7. Build and host tests

- Config `crownlte-int14.config` (de8e1bb6), unchanged and stable under olddefconfig.
- **W=1 (LLVM-18): 0 warnings** on all 9 changed C files (`sec_ts_y771.c`, `dw_mmc-exynos.c`,
  `dw_mmc.c`, `max77705-ro-battery.c`, `pwm-samsung.c`, `crownlte-acpm-sd.c`, `acpm_mfd.c`,
  `crownlte-max77705-pmic.c`, `exynos9810-max77705-muic.c`) and on every user of a changed header
  that the config builds (`s2mps18-acpm.c`, `crownlte-sec-nfc.c`, `dw_mmc-pltfm.c`,
  `rtc-s2mps18-acpm.c`, `crownlte_shub_s2.c`, `cal-if.c`, `exynos9810-audio-a3.c`,
  `exynos9810-audio-a4a.c`; the Mali self-test object builds through its own Makefile path and
  compiled in the Image build with 0 warnings).
- **Image** (full base build at f7647c1e7: 73 warnings, all vendor bcmdhd, as int14; incremental
  int15 builds 0 warnings): `fcc327c76f0f79e0fd2527f7cf24e6901aa0c8636daee6b0d6b5608a85f3b221`
  at d914656cf; a re-make compiles nothing; `scripts/crownlte-shub-guard.sh s2` rc 0. (The Image
  hash changes with every relink through the banner's build number and time.)
- **Host suite** (`/mnt/ssd/int15-tools/tests-i15.sh` = int14's suite on this tree + the int15
  tests), every entry PASS:

| Test | Result |
|---|---|
| int14 suite (shub, eint, loglimit, rail-outcome, e9810-sleep, display, panel, sec-nfc x3, touch-lp, hw6-order, cal-clk, int14-refusal, audio-pm + 6 mutations, a6, a5b, gen_mdnie) | all as int14 |
| touch-lp-model-test (with the home-key call) | 6279514 checks, 0 failures |
| max77705-typec-model, owner and raw 0x66 paths | 19 scenarios + 20000 storms PASS; hook 4 scenarios + 20000 hook storms PASS |
| typec model `MODEL_BAT_NOLOCK=1 MODEL_SCEN=cnfg00` | FAILS as intended (the battery CNFG_00 RMW without the lock) |
| kick49-test (lock stubs) / kick49-mutants | 1650000 polls, 0 mismatches / 54 of 54 caught (2 new: the lock dropped) |
| max77705-pmic-test (new, G-HAPTIC/G-LED maths against 4.9 oracles) | 2477692 checks, 0 failures; 3 of 3 mutants caught |
| sd-rail-policy-test (new, G-SD) | 16777748 cases, 0 failures (4.9 and 6.12 vsel 0x28/0x28/0x00); the old 0x3c design fails it |
| rail-outcome-test | 864 cases, 0 failed |
| i15check (DTBs) / dt-bus-check | PASS / 7 DTBs, 0 findings |

## 8. Packs (fix round 6)

- Kernel: KO `/mnt/ssd/int15-tools/ko`, Image
  `45d8cdf1a1ba1157ff6d1e198dc88090994c512caf45c17571ceb73cc61a656b` (f8475cc47), config
  de8e1bb6, the five trial DTBs of section 6 (unchanged by all six fix rounds).
- Inputs: ramdisk **build-41** `9c899d792103106853ad0ca181560c7e8755d4a0e4ca6ce88ca63a4574b27ad5`
  (`romram-adb-audio-pid1` 04d7074, 600 s), shim `bbea9590ba9bf57c673cee723e4e6817c08cdea7`,
  parent `a8198be0`, restore RECOVERY `8763860c`. Each recovery.img is 68149248 bytes; the loader
  sha of each pack is in its PROVENANCE.txt.

| Pack | recovery.img sha256 | manifest.json sha256 |
|---|---|---|
| `rom-ram/pack-romram-int15-gates` | `15b8735e51682bdb626175e06dc50c82846ac8db29a58db6c9d81e5ddd5ede39` | `fa352cd0e6e5bbf1e80349291c84f3d20742c45d8e6a66c76bf8bec00e6eec77` |
| `rom-ram/pack-romram-int15-haptic` | `04bde6fd07f94a6e5b69a2ef0d12d2076d1b326144cd245ae1e1208d6ac6fbd1` | `124b547d87e7e9c01d1f9b0c926fed365e3c0c216bf0d9d2595b9fbd5354ecd5` |
| `rom-ram/pack-romram-int15-led` | `e3f7963d644fa702d01e94ce797a53c55d2311a9c0c072c8b8199f2ba6c93f93` | `e95fb204fb7cb5105470ae1051b6a2633f1b132b080086be3cf8cd9af3c2bf46` |
| `rom-ram/pack-romram-int15-sd` | `a009d2fac2e7fd42839a3a6e8437815c3f7ea515733cd78eae89bc74f024da6d` | `a144b4511a1d98587520739eab5d2385e0a2ba703affad80d0d7aff1aa90e252` |
| `rom-ram/pack-romram-int15-otg` | `615ded541b40d909736b4c201ce3095d02efaf3bb32c90b37ac7dd5f2ac013ea` | `cf2325dd5fdeb414baa8f604a669e0a7473aa7f077a210308e511214fe88103e` |

PC: `trial-romram-20261104\int15-gates\`, `\int15-haptic\`, `\int15-led\`, `\int15-sd\`,
`\int15-otg\`, each with `PROVENANCE.txt` and `SHA256SUMS` (sha256 verified after the copy). The
packs contain device data: do not publish.

Superseded (`SUPERSEDED.txt` in each, do not run):
- `int15-*-s6` (gekko and PC): the fix-round-5 packs Sol R6 reviewed (af50f66f9, Image
  `06aafbdf...`): gates `95a6abb1...`, haptic `79947ab1...`, led `4d9088a1...`, sd `576d8781...`,
  otg `cd27d6ee...`.
- `int15-*-s5` (gekko and PC): the fix-round-4 packs Sol R5 reviewed (3518cc857, Image `5e60ee12...`).
- `int15-*-s4`, `-s3`, `-s2`, `-s1` (PC only): the packs Sol R4 to R1 reviewed; their gekko copies were
  deleted for disk space (owner permission) after checking each manifest's kernel commit
  (a0b62b289, 203232a57, d465f5e35, d914656cf) and recovery.img sha against its pack log and
  provenance.
- `int15-*-f1a` (PC only): an interim round-1 set (f9c344c04), never run; the gekko `-f1a` and `-r0`
  sets were deleted likewise.

## 9. Test plan

The attended checks are in the ROM-RAM RUN-SHEET section "int15" (`romram-adb-audio-pid1-sleep`
f2ad429). Order: **int15-haptic** (the intensity-0 no-drive check first: if the motor moves,
G-HAPTIC closes again), **int15-led**, **int15-sd**, **int15-otg**, then **int15-gates** only after the
four passed. Each pack: read the `int15 selftest` line first (any FAIL: stop), then the gate's
steps with read-only dumps; the abort criteria per pack are in the RUN-SHEET. A gate moves to the
daily DTB only after its pack passed and Sol approved.

### The SD power-off order: facts and assumptions (fix round 4, Sol R4-S12)

**Verified** (DT49 and this tree's DT, read, not measured):
- vmmc is the S2MPS18 LDO31 (L31CTRL 0x68) and vqmmc is LDO2 (L2CTRL1 0x4A);
- the card host's CLK, CMD and DAT pins have their internal pulls disabled (`samsung,pin-pud = <0>`
  in `exynos9810-crownlte-hw3-sd.dtsi`, as DT49);
- card detect is a separate GPIO (gpa1-5, active low) with its internal pull disabled.

**Not shown by any evidence we have** (no schematic, no measurement): the external pull-up
supplies of the CMD/DAT lines, a level shifter and its wiring, any power-off isolation between
the host I/O bank and the card, and whether any I/O pull is fed from vmmc.

**So the int15 order is a design choice on an unverified assumption.** The 9810 host powers off
with the clock stopped (confirmed, fix round 4 S11), then vqmmc off, then vmmc off, and the
provider refuses vmmc off unless vqmmc reads off, on every path. **From fix round 6** (owner
decision, section 16) an unconfirmed clock stop after a controller reset no longer keeps the
rails on: the card is powered off anyway in this order, on a second assumption, that with vqmmc
(LDO2) off the SD pads cannot drive CLK/CMD/DAT into the card. The evidence for it (4.9 DT49 and
source, file:line in section 16): E1 LDO2 is "vqmmc", LDO31 "vmmc"; E2 the dwmmc2 node has no
pad/I/O supply property; E3 the gpf1 SD pins and states have no supply or pad-voltage property; E4
4.9 sets the host signalling level only through the LDO2 voltage (`dw_mmc.c:1983, 1993, 2014`, no
`dw_mmc-exynos` voltage hook); E5 no 9810 pad-voltage-select or MMC2 pad-retention register exists
in 4.9. E4 and E5 show the host-side SD signalling level follows LDO2 alone (the gpf1 pad bank or
an LDO2-powered level shifter); **not shown** (E6): which of the two, and that no other supply can
drive the lines with LDO2 off. A documented, hardware-unverified assumption, with 4.9's own
behaviour (power off anyway after a clock-stop timeout) as precedent. It rests on the assumption that a
powered host I/O rail into an unpowered card may back-power the card, while the card powered with
its host I/O bank off and the bus idle is the harmless direction. Both are plausible from the
verified facts above, but neither is proven for this board; 4.9 used the opposite order (vmmc
first) without known field problems.

**G-SD promotion criteria (to the daily DTB).** G-SD reaches the daily DTB only with hardware
evidence from the attended `int15-sd` run (RUN-SHEET int15-sd, expendable card), all of it:
1. the self-test PASS and the hw3 line at boot, without a card and with one;
2. card insert and eject (idle) at least 5 times each, every power-off in the vqmmc-then-vmmc
   order, `rail_regs` never vmmc off with vqmmc on;
3. eject during a large write, then the card checked offline on a PC (`fsck`/`chkdsk`): only the
   expected damage of the interrupted write, and after a reformat a clean check;
4. suspend/resume with the card mounted at least 5 cycles, the card still mounted and readable;
5. power-off/on cycles (full shutdown and boot) with the card in, at least 3, the card then
   checked offline on a PC with **fsck clean**;
6. no `refused`, `not confirmed`, `powering off anyway` (the forced power-off, fix round 6) or
   I/O error line outside step 3, and no kernel warning;
7. evidence for the isolation premise itself (E6), which steps 1-6 cannot establish: successful
   cycles and a clean fsck do not show that nothing drives CLK/CMD/DAT with LDO2 off, nor that no
   back-powering occurs. Required: schematic/component evidence for the SD pad bank or level
   shifter supply (the gpf1 bank's supply pin, or the shifter's VCCA/VCCB), or an electrical
   measurement (CLK/CMD/DAT and the card VDD with LDO2 off and LDO31 on, and with LDO31 off and
   LDO2 on: no driven level, no back-powered card VDD). Without it, the forced power-off stays a
   trial-only policy;
then Sol approves the promotion. Until then G-SD stays closed in the daily DTB.

## 10. Open points and owner decisions

- **SD on the daily (Q1):** held as int14 r6 (section 3). After the int15-sd pass the owner decides
  whether G-SD opens in the daily (then the host comes up with the gate).
- **L2CTRL1 at boot (SD Q2):** never read on hardware; 0x28 is inferred from 4.9. Anything else:
  `hw3 selftest: sd-rails FAIL unknown state` and every rail operation refused (by design);
  int15-sd step 1 reads it.
- **SD rate limit (SD Q3):** 60 "on" per rail per 60 s replaces hw3's 20 per 60 s shared: a change
  of a reviewed value, for Sol.
- **Home-key click (haptic Q1):** resolved by fix round 1 (Sol R1-S2): the normal PWM path at the
  current intensity, no drive at intensity 0 (section 2.1). Only reachable with the touch force key,
  which no current DTB enables.
- **PWM tick maths (haptic Q2):** one tick off 4.9 (0.08 % in frequency) to keep the neutral exactly
  50 %; or match 4.9's rounding.
- **`/sys/class/leds` (LED R3):** not ported (needs LEDS_CLASS, no consumer); owner decision.
- **Charger watchdog during OTG (OTG Q1):** checked attended (int15-otg step 4).
- **The battery lock R1 (cb2223a94):** a lock only, but in `max77705-ro-battery.c`; chg-49 should
  keep both lock pairs when it changes `mx_chg_restart()` / `mx_chg_on_owed()`. If the owner prefers
  that file untouched in int15, dropping the commit reopens a rare lost-bit race between
  G-CHG-RESTART and the boost (the typec model shows it).
- **G-CHG-MODE information (OTG R2):** 4.9 clears CHG during OTG (mode 0x0e) and moves CHGINSEL at
  sink/PR_Swap; 6.12 keeps CHG (0x0f) and never writes CHGINSEL. Charger mode: not touched.
- **chg-49 HV work:** attach through the hook of section 2.5; command submission is not built.

## 11. Fix round 1 (Sol R1 = CHANGES: S1, S2 blockers; S3, S4, S5; plus chg-49 Sol R2-S7)

| # | Finding | Fix | Commit |
|---|---|---|---|
| S1 [blocker] | `dw_mmc.c`: after UHS left LDO2 at vsel 0x00, two failed 2.8 V restores let `mmc_set_initial_signal_voltage()` fall back to 1.8 V and POWER_ON enable LDO2 at 0xc0 for a card at 2.8/3.3 V signalling | `dw_mci_switch_voltage()` refuses 1.8/1.2 V unless the card accepted CMD11 (`1.8 V signalling refused: no CMD11 accepted`); a `vqmmc_sig_ok` flag (cleared at power-up/off and by a failed vqmmc change) blocks the vqmmc enable and every request (-EIO) until 2.8 V is confirmed; the next power-up retries. Host driver only, mmc core unchanged; stricter than 4.9 (which had the same fallback) | `8775e61c8` |
| S2 [blocker] | the home-key click set MCONFIG LRA\|EN with the PWM stopped (could drive at intensity 0) | the normal run path: validated PWM duty for the current intensity before EN, 7 ms, the normal stop; intensity 0 = no drive; any configuration failure stops through the normal stop; blocked/quarantined/suspended: -ESHUTDOWN, no write. Deviation from 4.9 documented (section 2.1) | `fe11ae8bd` |
| S3 | hook: queued events carried no consumer identity, so C1's result could reach C2 after a handover | a registration generation `s9p_hook_gen` (odd = registered) stamped on each event when the poll starts; dispatch only to that registration, others discarded and counted (incl. a handover inside the callback with events queued behind it) | `f9c344c04` |
| S4 | a failed trial self-test did not block normal activation (SD registered the rails, OTG cleared `st_pending`; haptic/LED released the object, so a failed cleanup was not retried) | a FAIL blocks the gate for the boot, cleanup kept (section 5): SD no rail registration; OTG no boost, interrupt off, masks restored (roles and the path switch keep working); haptic/LED activation refused at the only EN/LEDEN write points, object kept for the stops at suspend/shutdown/remove and the EN-off retry | `88ea82000`, `f9c344c04`, `fe11ae8bd` |
| S5 | the advertised haptic/LED and SD checks ran only arithmetic/parser/policy helpers | host models of the real operational code with fault injection: `max77705-pmic-model` (probe, run, expiry, restart, home key, packets, multi_freq, suspend/resume, shutdown, remove, self-test PASS/FAIL over a simulated 0x66 register file and PWM timer 1), `sd-power-model` (the real provider + the real dw_mmc/mmc-core power-up and signal-voltage functions over a simulated PMIC/regulator core/card), the typec model's new S3/S4 scenarios; mutants for each finding | `fe11ae8bd`, `2c45276dc`, `f9c344c04` |
| chg-49 R2-S7 | CNFG_02 is shared: the OTG side RMWs bits 7:6, chg-49 bits 5:0, whole-byte writes without shared serialization | the existing lock is the shared CHG_CNFG lock (CNFG_00, CNFG_02), held for every CNFG_02 RMW of the OTG paths (on, restore, teardown, error undo, pending retries); only 7:6 written, from a read under the lock; field ownership in section 2.5 | `d465f5e35` |

**Every Sol reproduction is a regression test that fails on the code before the fix** (in the
suite, `/mnt/ssd/int15-tools/tests-i15.sh`, entries marked "must FAIL"):
- S1/S4 (SD): `sd-power-model.sh --rev dd8a5c3d4`: 82 checks, 11 failures
  (`S1-failed-restore-after-uhs`: "I1 LDO2 on at 1.8 V (0x4a 0000 -> 0xc0) without CMD11", "I2
  command 0 reached the card at 0x4a=0xc0"; `S1-no-1v8-without-cmd11`; `S4-selftest-fail-blocks`;
  `S4-selftest-unavailable-blocks`); the tree: 79 checks, 0 failures; 4/4 mutants killed (1.8 V
  fallback accepted, self-test ignored, card I/O not blocked, vqmmc without vmmc).
- S2/S4 (haptic/LED): `max77705-pmic-test.sh` on the dd8a5c3d4 driver: 15 failures ("MOTOR_EN set
  with the PWM stopped", the click at intensity 0 set MOTOR_EN, EN after a failed PWM config, the
  PWM running and the LED lit after a failed self-test); the tree: maths 2477692 checks + model 183
  checks, 0 failures; 7/7 mutants (incl. homekey-en-without-pwm, missing-expiry-stop,
  ignored-haptic-selftest-fail, ignored-led-selftest-fail).
- S3/S4 (OTG): the typec model on the dd8a5c3d4 driver fails `s1_hook_gen` (C1's result reached C2),
  `s1_selftest_fail` (the interrupt still serving after the FAIL) and `selftest` "0x66 owner never"
  (the boost came on after the FAIL).
- R2-S7: `s1b_cnfg02` (25 interleavings) fails on the f9c344c04 driver with a charger RMW at CNFG_02
  read 1 (OTG off/restore), 2 (OTG on) and 4 (error undo), and with the charger writer unlocked;
  typec mutants 6/6 (nogen, selftest-ignored, boost-not-refused, irq-left-on, cnfg02-nolock,
  restore-whole-byte).

**Unchanged with the gates closed:** the closed-gate log lines and writes in the pmic model equal
dd8a5c3d4's; the SD daily path still registers nothing (c6a52710a); the typec no-consumer trace
(I2C transfers, poll times, log lines) is identical for d465f5e35, f9c344c04 and 70d8056f6 (owner
path `b37da49d18763a37`, 120002249 transfers; raw `472a3ef30b3fadaa`). The DTBs are unchanged.

**Build (d465f5e35):** W=1 0 warnings on every changed object (`crownlte-max77705-pmic.o`,
`dw_mmc.o`, `dw_mmc-exynos.o`, `dw_mmc-pltfm.o`, `crownlte-acpm-sd.o`,
`exynos9810-max77705-muic.o`, `max77705-ro-battery.o`, `sec_ts_y771.o`); Image rc 0, 0 warnings,
`024d0a11...`; re-make compiles nothing; config unchanged; shub guard rc 0.

**Host suite (d465f5e35):** 47 entries; every required-pass entry rc 0, all 10 "must FAIL" entries
fail. typec model 19 scenarios + 20000 storms and 7 hook scenarios + 20000 hook storms on both
paths (754993 events, 37926 results and 18587 PD messages discarded for an earlier registration,
98328 charger CNFG_02 RMWs); kick49 1650000 polls + 54/54 mutants; touch-lp 6279514 checks;
sd-rail-policy 16777748 cases; i15check PASS.

**RUN-SHEET** (`romram-adb-audio-pid1-sleep` a8674d6): every self-test FAIL must be followed by its
"blocked for this boot" line (abort otherwise); int15-sd lines that must never appear and the exact
2.8 V restore order after UHS; the home-key click honours intensity 0.

## 12. Fix round 2 (Sol R2 = CHANGES: S6 blocker, S7, S8; R1 S1-S3 and S5 resolved, S4 open via S6)

Sol R2 also passed the shared-lock audit: every CNFG_00/CNFG_02 RMW takes the lock, no inversion,
OTG writes only 0xc0 of CNFG_02.

| # | Finding | Fix | Commit |
|---|---|---|---|
| S6 [blocker] | a USB-C self-test FAIL with CNFG_00 already holding OTG\|BOOST at boot left the boost on: `vbus_on` stayed false, so no cleanup cleared the bits (Sol: CNFG_00 0x0f after the FAIL, a detach and shutdown, zero charger writes) | with G-OTG open the driver tracks a boost it did not switch on (`t->stray`, read once at the first poll, retried while unreadable), whatever the reason; it clears only OTG\|BOOST under the shared CHG_CNFG lock, reads it back, waits 4.9's 50 ms; until confirmed off: retried every poll, the `max77705-otg` wakeup source held, system sleep refused, deep vetoed (arbiter otg-host), no new session; remove/shutdown try too. It runs after a self-test FAIL as well (cleanup, not activation). The model's `write_faults` exemption no longer covers a boost on without a session | `203232a57` |
| S6 cross-check, SD | rails left on by the boot firmware stay on after a self-test FAIL (not registered) | gate open + FAIL: vqmmc then vmmc off through the exact 4.9 off request (mask 0xc0, value 0x00), read back, at most 3 tries each 1-2 ms apart, vmmc only after vqmmc is confirmed off, a non-4.9 state left as found and reported; gate open + PASS: the rails register vqmmc first so the 6.12 unused-rail late cleanup (~30 s, no card) switches the I/O rail off first, as 4.9's late cleanup did | `12bf73426`, `88f290651` |
| S6 cross-check, haptic/LED | a motor or LED found active at probe | motor: already cleared at probe in every open-gate case (EN off first, PWM stopped, retries, suspend refused while owed), now covered by the model; LED: a blocked LED after a FAIL now clears everything it may have found lit (the 4.9 reset plus all LEDEN incl. LED0) right after the FAIL and at shutdown/remove | `ec5f4bfbb` |
| S7 | `led_blink` wrote LEDEN after failed current writes (`ret \|=`): Sol: three failed red-current writes, -EIO, yet LEDEN 0x08, red at the stale 0x55 | LEDEN only after the reset, the currents and LEDBLNK all read back; any failure: the 4.9 LED-off and -EIO. Same rule for `led_pattern` (each step only after the previous read back, off on failure) and `led_r/g/b` (an unconfirmed enable turned off again); haptic `cfg_ok`: after a failed BIASEN/LRA/DIVIDER init (e.g. at resume) the next run retries it once and refuses MOTOR_EN if it fails (new invariant I6: EN only with BIASEN and DIVIDER_128 set). The off paths keep accumulating errors on purpose (every step must be tried); the full `ret \|=` site list is in hl-audit.md section 11 | `ec5f4bfbb` |
| S8 | RUN-SHEET int15-sd step 4: pulling a mounted card during a large write can corrupt filesystem metadata; no expendable-card prerequisite | an expendable, freshly formatted card with nothing of value is required; corruption is stated as possible and expected; an offline filesystem check on a PC (`fsck.vfat -a` / `fsck.exfat` / `chkdsk /f`) or a reformat before reuse | romram-src `3e015f3` |

**Closed gates (daily) unchanged.** No CNFG_00 read, no PMIC or MAX77705 write with the gates
closed (model and trace checks). Residual risk, not changed by rule: with G-OTG closed a boost
left on by the boot firmware or a previous kernel is neither seen nor cleared (4.9's own shutdown
writes CNFG_00 = 0x04); the read-only battery monitor reads CNFG_00 every poll and could log it -
an owner decision. Likewise SD rails left on at boot stay on with G-SD closed (4.9's late cleanup
would have switched them off); the hw3 line shows their state.

**Regressions, each failing on the 8ac03a00b code** (suite entries "must FAIL"):
- S6 OTG: typec `s2_stray` on the 8ac03a00b driver: the boost on without a session is not tracked.
- S6 SD: `sd-power-model --rev 8ac03a00b`: 5 failures (`S6-found-on-fail-cleared`,
  `S6-off-retried`, `S6-off-fails-bounded`, `L-late-cleanup-no-card`).
- S7 + LED cross-check: `max77705-pmic-test.sh` on the 8ac03a00b driver: 16 failures (nine LED
  config/read-back cases incl. Sol's LEDEN 0x08 at the stale 0x55, five for a run after a failed
  resume init incl. I6, two for an LED found lit after a FAIL).
- New mutants: typec `stray-not-tracked`, `stray-off-unconfirmed` (8/8 caught); SD M5 found-on rails
  not cleared, M6 failed off not retried, M7 vmmc registered first (7/7 killed); pmic
  leden-after-config-error, pattern-half-on-error, run-over-failed-init,
  found-motor-not-cleared-at-probe, found-motor-not-cleared-after-fail,
  found-led-not-cleared-after-fail (13/13 caught).

**Build (203232a57):** W=1 0 warnings (`crownlte-max77705-pmic.o`, `crownlte-acpm-sd.o`,
`exynos9810-max77705-muic.o`, `max77705-ro-battery.o`); Image rc 0, 0 warnings, `6d972361...`;
re-make compiles nothing; config unchanged; shub guard rc 0; DTBs unchanged.

**Host suite (203232a57):** 50 entries; every required-pass entry rc 0, all 13 "must FAIL" entries
fail. typec 19 scenarios + 20000 storms and 8 hook scenarios + 20000 hook storms on both paths;
pmic maths 2477692 + model 249 checks; sd-power-model 105 checks; kick49 1650000 polls + 54/54;
sd-rail-policy 16777748; touch-lp 6279514; i15check PASS. The typec trace with G-OTG open has one
more CNFG_00 read per instance (the found-on check); without it the trace equals 70d8056f6's.

**RUN-SHEET** (romram-src `3e015f3` S8, `b8c194f` round-2 additions): the found-on boost line and
its abort; the SD FAIL "rails confirmed off" lines and new step 1b (late cleanup, vqmmc first); the
LED goes off after a failed write; two haptic I2C error lines.

## 13. Fix round 3 (Sol R3 = CHANGES: S9, S10 blockers; R2 S7, S8 resolved; R2 S6 and R1 S4 open via S9)

Sol R3 confirmed: the stray-boost cleanup does not race a legitimate session (t->lock serialises
it, the CNFG_00 mask keeps CHG), and the SD found-on FAIL path is correct.

| # | Finding | Fix | Commit |
|---|---|---|---|
| S9 [blocker] | an unreadable initial CNFG_00 left the found-on boost check pending without the suspend/session protections (Sol: `CNFG_00=0f pending=1 stray=0 vbus_on=0 wake=0 veto=0 prepare=0`) | a boost not yet ruled out counts as on (`tc_stray_owed()` = confirmed stray or pending check, G-OTG open): wakeup source held, no new session, `.prepare` -EBUSY ("not yet ruled out, CNFG_00 unreadable"), deep vetoed, until a read shows no boost or the found boost is confirmed off; teardown tries the check once more, then gives ownership up with a log line. Unknown-state audit of the driver: every unknown state now counts as the unsafe side (otg-audit.md section 15) | `a571f697f` |
| S10 [blocker] | the SD late cleanup carried on to vmmc when the vqmmc disable failed or its status was unreadable (`L2=e8 L31=28`: vqmmc on with vmmc off, invariant I3); 4.9's host power-off switched vmmc off first | in the provider ops: vmmc off refused (-ECANCELED, "refused, nothing consumed") unless vqmmc freshly reads off, vqmmc on refused unless vmmc freshly reads on; the self-test FAIL cleanup checks the same; the late cleanup's one shot leaves vmmc on (safe) if vqmmc does not go off. The 9810 dw_mmc power-off now stops the clock, then vqmmc off, then vmmc off (if vqmmc is refused, vmmc keeps its reference and the next power-off retries both). **Deliberate deviation from 4.9** (vmmc first, `dw_mmc.c:1924-1933`), **hardware-unverified** (fix round 4, Sol R4-S12): see "The SD power-off order: facts and assumptions" in section 9. Other dw_mmc hosts keep the upstream order | `57019d2f7`, `b270d7992`, `7f6a92689` |
| closed-gate leftovers | a boost or SD rails left on by the boot firmware with the gate closed went unreported | log-only, once-per-boot warnings in the read-only monitors (section 3): the battery monitor (`mx_otg_closed_check()`) using the new `exynos9810_max77705_otg_gate_state()` (1 armed, 0 closed, -EAGAIN undecided; set at the end of the USB-C probe, reset at remove), and the SD provider probe | `a0b62b289`, `a571f697f`, `57019d2f7` |

**Regressions, each failing on the f2da6dae3 code** (suite entries "must FAIL"): typec
`s3_pending` on the f2da6dae3 driver (wakeup not held, no VBUS for the arbiter while the check is
pending); `sd-power-model --rev f2da6dae3` 21 failures (all seven S10 scenarios, incl. Sol's
`S10-cleanup-vqmmc-off-fails: I3 write 0x68: vqmmc on with vmmc off (0x68=0x28 0x4a=0xe8)`,
`S10-cleanup-vqmmc-unreadable`, `S10-power-off-vqmmc-refused`, `S10-closed-found-on`; the model now
checks I3 at every PMIC write). New mutants: typec `pending-not-protected` (9/9 caught); SD M8 vmmc
off without the fresh vqmmc read, M9 rails registered with the gate closed, M10 no closed-gate
warning, M11 vmmc powered off first, M12 vqmmc on without the fresh vmmc read (12/12 killed);
`bat-otg-closed-test.py` (new): one warning per boot with the register value and "left unchanged:
gate closed", none for the gate armed/undecided or the boost bits clear (every gate state x all 256
CNFG_00 values), zero charger writes; mutants a CNFG_00 write, the once flag dropped, a warning while
undecided (3/3 caught).

**Build (a0b62b289):** W=1 0 warnings (`exynos9810-max77705-muic.o`, `crownlte-acpm-sd.o`,
`dw_mmc.o`, `dw_mmc-exynos.o`, `dw_mmc-pltfm.o`, `max77705-ro-battery.o`); Image rc 0, 0 warnings,
`aa40a2af...`; re-make compiles nothing; config unchanged; shub guard rc 0; DTBs unchanged.

**Host suite (a0b62b289):** 53 entries; every required-pass entry rc 0, all 15 "must FAIL" entries
fail, each for its intended reason (no build error in the old-driver builds). typec 19 scenarios +
20000 storms and 10 hook scenarios + 20000 hook storms on both paths, the no-consumer trace (without
the s2 found-on read) still equal to 70d8056f6's; sd-power-model 253 checks; pmic maths 2477692 +
model 249 checks, 13/13 mutants; kick49 1650000 polls + 54/54; sd-rail-policy 16777748; touch-lp
6279514; i15check PASS.

**RUN-SHEET** (romram-src `5c82234`): the two closed-gate lines that may appear on any boot incl.
the daily; int15-otg: an unreadable CNFG_00 keeps the boost treated as on, abort at reboot;
int15-sd: vqmmc off before vmmc off on every power-off, the refusal lines that must not appear,
`rail_regs` never vmmc off with vqmmc on.

## 14. Fix round 4 (Sol R4 = CHANGES: S11 should, S12 and S13 nits; R3 S9/S10, R2 S6, R1 S4 resolved)

Sol R4 confirmed the closed-gate warnings add no hardware read or write.

| # | Finding | Fix | Commit |
|---|---|---|---|
| S11 | the SD rail shutdown went ahead when stopping the card clock failed: `dw_mci_setup_bus()` -> `mci_send_cmd()` only logged a busy or update-clock timeout (void), so the idle-bus prerequisite of the power-off order was not guaranteed; the model stubbed `dw_mci_setup_bus()` | `mci_send_cmd()` and `dw_mci_setup_bus()` report whether every clock-update command was accepted (other callers ignore it: upstream behaviour kept); on the 9810 host only, a failed clock stop at power-off gets one controller reset and a second clock stop; if that fails both rails stay on with consistent references (vqmmc as a refused disable, vmmc keeps `regulator_enabled`, PWREN set), logged `card clock stop not confirmed: rails left on, next power off retries`, and the next power-off retries. 4.9 (`dw_mmc.c:1489-1513`) retried 50 times with a reset, logged "Timeout sending command" and switched both rails off anyway: deliberate deviation, 9810 host only. The SD model now runs the real `dw_mci_wait_while_busy()`, `mci_send_cmd()` and `dw_mci_setup_bus()` against a simulated controller that can time out the update-clock command and the busy wait | `41a3be678`, `54ee03f36` |
| S12 | the docs presented the electrical rationale of the power-off order as fact | the facts DT49 shows are separated from the circuit assumptions it does not show; the order is recorded as a hardware-unverified design choice; explicit **G-SD promotion criteria** (section 9 and the RUN-SHEET): the attended int15-sd run with insert/eject, eject during a write, suspend/resume and power-off/on cycles with fsck clean, then Sol approval. The code comments (dw_mmc power-off, provider rail dependency) say the same | this file, `41a3be678`, `30b1a19c4`, romram-src `0c4f4cd` |
| S13 | the closed-gate boost warning was once per device instance (a rebind resets it) | static once flags: battery monitor `mx_otg_closed_warned`, SD provider `sd_found_on_warned` | `1082c83e7`, `30b1a19c4` |
| owner S9 policy | keep refusing suspend while the boost state is unknown; bound the retries, show the fault | every retry that keeps the boost protection (the unresolved first CNFG_00 check, the clear of a found boost, our own boost's off) backs off 500 ms doubling to a 60 s cap, reset on success, without slowing the USB-C poll (CC/PD/roles keep their period); the wakeup source, the sleep refusal and the deep veto stay until a confirmed boost-off or a read showing no boost; a summary line at the first failure and then at most once per minute (`VBUS boost state unresolved: ...`, `... resolved after ...`); a read-only `otg_boost_state` sysfs file, only with G-OTG armed: `state=<off\|session\|found-on\|unknown\|off-unconfirmed\|given-up> wakeup= sleep_refused= deep_veto= failures= since_s= next_retry_ms=`. The policy holds on every DTB where G-OTG is armed, the daily included once G-OTG is promoted; with G-OTG closed (today's daily) the USB-C driver has no boost state to resolve (it does not read CNFG_00), and the battery monitor's closed-gate warning reports a boost found on | `9f486c762`, `3518cc857` |

**Regressions, each failing on the cce0f78d9 code** (suite entries "must FAIL"): `sd-power-model
--rev cce0f78d9` 11 failures (`S11-clock-stop-timeout`: "I6 vqmmc off with the card clock not
confirmed stopped", `S11-clock-stop-busy`, `S11-clock-stop-retry`, `S13-warning-once`: "closed-gate
warning 2 times over two probes"); typec `s4_backoff` on the cce0f78d9 driver (retries every poll,
no backoff); the battery once-per-boot case through the `per-instance` mutant (reproduces
a0b62b289). New mutants: SD M13 rails off after a failed clock stop, M14 per-probe warning flag,
M15 no reset and retry (15/15 killed); typec `no-backoff-cap`, `released-before-confirmed`,
`log-every-retry` (12/12 caught); battery `per-instance` (4/4 caught).

**Build (3518cc857):** W=1 0 warnings (`exynos9810-max77705-muic.o`, `crownlte-acpm-sd.o`,
`dw_mmc.o`, `dw_mmc-exynos.o`, `dw_mmc-pltfm.o`, `max77705-ro-battery.o`); Image rc 0, 0 warnings,
`5e60ee12...`; re-make compiles nothing; config unchanged; shub guard rc 0; DTBs unchanged.

**Host suite (3518cc857):** 55 entries; every required-pass entry rc 0, all 17 "must FAIL" entries
fail, each for its intended reason. typec 19 scenarios + 20000 storms and 11 hook scenarios + 20000
hook storms on both paths; the G-OTG-closed trace (`MODEL_TRACE_CLOSED`) and the no-fault trace are
identical to 70d8056f6's (the backoff changes only the retry timing of G-OTG-open instances with a
failed CNFG_00 access, by design); sd-power-model 358 checks; pmic maths 2477692 + model 249;
kick49 1650000 polls + 54/54; sd-rail-policy 16777748; touch-lp 6279514; i15check PASS.

**RUN-SHEET** (romram-src `0c4f4cd`, `1564643`): the card-clock-stop line that must not appear;
the power-off order marked hardware-unverified; the G-SD promotion criteria; the closed-gate
warnings at most once per boot; int15-otg reads `otg_boost_state` at boot, in and after a session,
and an unresolved state is an abort criterion with a 5-minute limit.

## 15. Fix round 5 (Sol R5 = CHANGES: S14, S15; R4 S12 and S13 resolved, S11 open via S14/S15)

Sol R5 passed everything else, including the S9 backoff, the timer lifetime and the sysfs status.

| # | Finding | Fix | Commit |
|---|---|---|---|
| S14 | after a failed clock stop the rails stayed on, and the next power-up restored 3.3 V signalling while the same powered UHS card was still in 1.8 V mode (a controller reset does not reset the card); Sol: CMD0 after recovery reached the card at `0x4a=0xe8 (card at 1.8 V)` | an incomplete power-off latches a 9810-host **pending power-off**: every request fails at once with -ENOMEDIUM (as if the card were gone), every `set_ios` except a power-off is refused (no power-up, no clock), signal-voltage changes fail; the latch clears only after a confirmed physical power cycle (clock stop confirmed, vqmmc off, vmmc off), then `mmc_detect_change()`: the card is initialized from scratch as a new insertion | `73db1482d` |
| S15 | "the next power off retries" was not guaranteed: the core had already set `ios.power_mode = MMC_POWER_OFF` so a second `mmc_power_off()` returns at once; suspend recorded the card suspended, runtime suspend gated the clocks without checking, shutdown of a suspended card skipped the power-off | a host-owned delayed work retries the full power-off independent of the core's power-mode shortcut: 10 ms (4.9's `mci_send_cmd()` poll) doubling to a 5 s cap, indefinitely, both rails on meanwhile (safe), failures logged on retries 1, 2, 4, 8, ...; system suspend (new exynos `.suspend`) runs the pending power-off first and, if it still fails, is refused (-EBUSY, logged) for at most 30 s after the latch, then the forced safe-order power-off is applied and the suspend proceeds (if even that is refused it suspends with both rails on, logged); runtime suspend returns -EBUSY while latched (clocks stay on); shutdown/poweroff (new `.shutdown`) and remove stop the retries, try once more, then force the rails off in the safe order (vqmmc, then vmmc) because the system is losing power anyway, also for a suspended card; CD removal keeps the latch until the rails are confirmed off. 9810 host path only, no mmc core change; 4.9 had no such state (it switched the rails off after a clock-stop timeout and never retried a failed disable): deliberate deviation | `73db1482d`, `af50f66f9` |

**Bounded suspend refusal (decision).** A stuck card or controller never blocks system sleep
indefinitely: at most 30 s of refused suspends after the latch (each attempt also runs one full
retry), then the shutdown-style forced safe-order power-off. Turning vqmmc off first unpowers the
host I/O bank, including the clock pin, before vmmc; this forced order is the documented exception
to "rails off only with the clock confirmed stopped", used only for suspend after 30 s and for
shutdown/remove. Like the power-off order itself (section 9) it is hardware-unverified.

**Regressions, each failing on the db0791bd1 code** (`sd-power-model.sh --rev db0791bd1`: 604
checks, 15 failures; every new scenario fails): `S14-cmd0-after-recovery` (Sol's case: "I2 command 0
reached the card at 0x4a=0xe8 (card at 1.8 V)"), `S15-second-power-off` (the core's power-mode
shortcut: "0x68=0xe8 0x4a=0xc0 latched 0"), `S15-fresh-init`, `S15-suspend-latched` ("want -EBUSY"),
`S15-shutdown-suspended-latched` (both rails left on), `S15-runtime-suspend-latched` (clocks gated),
`S15-cd-removal-latched`, `S15-backoff-bound` (30 retries: delay capped at 5000 ms, 5 log lines). The
model runs the real power-off, latch, retry work, suspend, resume, runtime-suspend and shutdown code
of `dw_mmc.c`/`dw_mmc-exynos.c` and the real core `mmc_power_off()` with its shortcut; a new check
fails if the card clock is enabled while a power-off is pending. New mutants (21/21 killed): M16 no
latch, M17 latch ignored by requests, M18 power-up allowed while latched, M19 suspend ignores the
latch, M20 shutdown skips the pending power-off, M21 recovery without a fresh init.

**Build (af50f66f9):** W=1 0 warnings (`dw_mmc.o`, `dw_mmc-exynos.o`, `dw_mmc-pltfm.o`,
`crownlte-acpm-sd.o`); Image rc 0, 0 warnings, `06aafbdf...`; re-make compiles nothing; config
unchanged; shub guard rc 0; DTBs unchanged. Daily (G-SD closed, no SD host): unchanged.

**Host suite (af50f66f9):** 56 entries; every required-pass entry rc 0, all 18 "must FAIL" entries
fail (the SD model on db0791bd1, cce0f78d9, f2da6dae3, 8ac03a00b and dd8a5c3d4 with 15/36/71/77/91
failures). sd-power-model 620 checks, 0 failures; the other entries as in section 14.

**RUN-SHEET** (romram-src `4acb968`): the latched-power-off lines that must not appear in a normal
run, what to record and the expected recovery if one does, the bounded suspend refusal, the
shutdown line; a latched power-off is a G-SD promotion blocker until understood (promotion
criterion 6 in section 9).

## 16. Fix round 6 (Sol R6 = CHANGES: S16, S17, S18; owner decision: the latch replaced; plus chg-49 Sol R4)

Sol R6 found three more holes in the fix round 5 power-off-pending latch: **S16** the 30 s suspend
bound could be bypassed (the card's own `_mmc_sd_suspend()` got -ENOMEDIUM and aborted the suspend
before the host callback ran); **S17** a successful retry cleared the latch right after the rails
went off, so a power-up could follow without the minimum off time and a UHS card might not reset;
**S18** `pm_runtime_get_sync()` errors were ignored (MMIO with the clocks off). **Owner decision:
replace the latch with a simpler design** for a failure (the controller will not confirm the clock
stop even after a reset) that should be close to impossible.

| Change | Detail | Commit |
|---|---|---|
| forced safe-order power off | at power-off: the clock stop confirmed, else one controller reset and a retry; if still unconfirmed, logged loudly (`card clock stop not confirmed after a controller reset: powering off anyway, vqmmc then vmmc`) and the card powered off anyway: vqmmc off (read back), then vmmc off; a rail the provider refuses keeps its reference. This matches 4.9 (power off after a timeout) with the safer order; the pad-supply premise is the documented, hardware-unverified assumption of section 9 (evidence E1-E6) | `4a3e97f82` |
| minimum off time | vmmc must have been off at least 1000 us (the core `mmc_power_off()` `mmc_delay(1)`) before it goes on again; a power-up that comes sooner waits in the 9810 power-up path (S17); a power-off left incomplete by a refused rail is retried before a power-up, and if that fails the power-up is refused (no vmmc, no signal voltage, no I/O) | `4a3e97f82` |
| removed | the latch, the retry work, the -ENOMEDIUM request blocking (S16), the runtime-suspend clock hold, the 30 s suspend logic, every `pm_runtime_get_sync()` path (S18), and the dw_mmc-exynos `.suspend`/`.resume`/`.shutdown`/runtime-suspend callbacks that only served the latch (`dw_mmc-exynos.c` back to its pre-round-5 content) | `4a3e97f82` |
| kept | rounds 1-5's other protections: no 1.8 V without CMD11, the vmmc/vqmmc dependency in the rail driver, the found-on cleanup, the closed-gate warning, the clock-stop result reporting | |
| CHG-on input re-check (chg-49 Sol R4) | section 4: re-read INT_OK/DETAILS_00 under the shared lock right before every CHG-on write; no valid input: CHG off, still owed; the unbind/shutdown restoration excepted | `f8475cc47` |

**Process note.** The SD agent first stopped (no code change) because the pad-supply evidence was
inconclusive (`sd-s6-STOP.md`). The owner's rule was to stop if the evidence showed the pads are
**not** powered from vqmmc; it did not show that (E4/E5 support the premise, E6 leaves it
unproven), so the integrator had the design implemented with the premise documented as an
assumption, as for the power-off order in fix round 4.

**Regressions.** SD (`sd-power-model.sh`, 590 checks, 0 failures, 18/18 mutants killed): Sol's
CMD0-after-recovery case (S14) now **passes** (the rails really go off and the card is power
cycled); new S18-forced-order, S17-power-up-too-soon, S17-power-cycle-refused,
S16-suspend-after-stuck-clock; the real core `mmc_power_off()`/`mmc_power_up()` and their delays
run, and a new check I7 requires vmmc off at least 1000 us before it goes on again. On af50f66f9
(the latch) it FAILS with 9 failures (`S14-cmd0-after-recovery: CMD0 after the recovery: -123, card
power cycles 0`, `S17-power-up-too-soon`, `S16-suspend-after-stuck-clock: card suspend: CMD7 -123
(a failure aborts the system suspend)`, ...); older revisions fail too (db0791bd1 14, cce0f78d9 21,
f2da6dae3 53, 8ac03a00b 59, dd8a5c3d4 74). New mutants M22 power off skipped after an unconfirmed
clock stop, M23 vmmc before vqmmc in the forced path, M24 minimum off time not respected, M25 no
power-off retry before a power-up; retired with the latch: the S15 latch scenarios and mutants
M13, M16-M21. Battery (`bat-chg-on-unplug-test.py`, new, real `mx_chg_restart_on`,
`mx_chg_on_owed`, `mx_chg_restart`, `mx_chg_restart_unbind`): an unplug between the CHG off and CHG
on of the immediate restart, and between the sample and the write of the owed (retry) and attach
CHG-on: CHG stays off, no write, still owed, then CHG set with the input back; the unbind
restoration still sets CHG unplugged and does not leak its exemption; on 058e218ab it FAILS (5
CHG-on writes without input); mutants 4/4 caught. kick49 PASS (1650000 polls, 0 mismatches; its
stub answers the re-read with a valid input, it does not model the race), kick49 mutants 54/54.

**Build (f8475cc47):** W=1 0 warnings (`dw_mmc.o`, `dw_mmc-exynos.o`, `dw_mmc-pltfm.o`,
`crownlte-acpm-sd.o`, `max77705-ro-battery.o`); Image rc 0, 0 warnings, `45d8cdf1...`; re-make
compiles nothing; config unchanged; shub guard rc 0; DTBs unchanged. Daily: unchanged (no SD host
with G-SD closed; the CHG-on re-check adds two reads only on a G-CHG-RESTART CHG-on).

**Host suite (f8475cc47):** 59 entries; every required-pass entry rc 0, all 20 "must FAIL" entries
fail.

**RUN-SHEET** (romram-src `0daab9c`): the round-5 latch lines and the round-4 rails-left-on line are
gone; the forced power-off line is what to report (with the vqmmc-then-vmmc pair and `rail_regs`);
G-SD promotion criterion 6 updated.
