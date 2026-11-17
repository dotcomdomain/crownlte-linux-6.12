# crownlte power gates: touch rails and charger watchdog kick

Status: build-only, not yet run on the phone. Both features are off unless the
DT opts in. Owner decisions: `roadmap/decisions-20261105/2-touch-power.md` and
`3-charger.md` on gekko (both approved 2026-11-05).

## 1. Touch rails (S2MPS18 LDO35/LDO43 over ACPM)

SBoot leaves the touch IC unpowered: L35CTRL 0x6C = 0x2C, L43CTRL 0x74 = 0x30
(vsel 1.8 V / 3.0 V, enable bits 7:6 clear). 4.9 turns them on with
`exynos_acpm_update_reg(type 1, reg, val, mask 0xC0)`, a firmware-side SPEEDY
read-modify-write (`s2m_enable()`, `s2mps18_core.c:116-129`). The APM firmware
handles every FUNC_UPDATE other than 0x32A/0xC0 as `(rd & ~mask) | (val & mask)`
(`g3d-power-domain.md`, APM 0x5064), so mask 0xC0 can only change bits 7:6.

DT opt-in, both needed:

| node | property | effect |
|---|---|---|
| `s2mps18-pmic` (`samsung,exynos9810-s2mps18-acpm`) | `samsung,touch-rail-update` | sealed policy bit `touch_rails`, logged by `write policy sealed: ... touch_rails=1` |
| `touchscreen@48` (`samsung,sec-ts-y771`) | `samsung,acpm-touch-power` | probe powers the IC; without it stage 1 is unchanged |

### What the ACPM transport allows (`acpm_mfd.c`, `acpm_mfd.h`)

Only with `touch_rails` sealed, only FUNC_UPDATE, type 1, mask 0xC0:

| request | precondition (PMIC read in the same locked section) |
|---|---|
| 0x6C val 0x80 (LDO35 on, mode 0b10 as 4.9) | 0x6C vsel 0x2C, mode 00 or 10; at most 2 per boot |
| 0x74 val 0xC0 (LDO43 on, mode 0b11 as 4.9) | 0x6C reads exactly 0xAC; 0x74 vsel 0x30, mode 00 or 11; at most 2 per boot |
| 0x74 val 0x00 (LDO43 off) | none |
| 0x6C val 0x00 (LDO35 off) | 0x74 mode 00 (LDO43 already off) |

Everything else stays refused: FUNC_WRITE and FUNC_BULK_WRITE to the PMIC or TOP,
any other register, value or mask. The G3D rail exception is unchanged.

### Sequence (`sec_ts_y771.c`)

1. Wait (`-EPROBE_DEFER`) until the S2MPS18 driver has sealed the policy. If the
   policy refuses touch rails, log it and continue unpowered (stage-1 "absent").
2. Read 0x6C and 0x74. Refuse unless vsel is 0x2C / 0x30 and modes are 00 or the
   4.9 mode; refuse LDO43-on-while-LDO35-off. Both already 0xAC/0xF0: no write.
3. LDO35 on, 1-2 ms, read back 0xAC.
4. Re-read 0x6C == 0xAC, LDO43 on, read back 0xF0.
5. 70 ms, then 4.9 `sec_ts_wait_for_ready()`: while the IRQ line is low, read
   events (READ_ONE_EVENT) until the boot-complete status event, 100 x 20 ms.
6. The existing stage-1 identify/start. If the IC does not ACK right after our
   power-on, one power cycle (off, 30 ms as 4.9 `sec_ts_reset_work`, on).
7. Off (LDO43 0x00, 4 ms, LDO35 0x00 only if 0x74 reads off) on any probe failure
   and in `.shutdown` (4.9 shutdown -> remove -> `sec_ts_power(off)`).
   Unbind/rebind via sysfs is disabled (`suppress_bind_attrs`). The self-test
   cleanup is registered before the rails go on, so no early probe return can
   leave them on.
8. At most 2 power-on sequences per boot (driver counter and transport counter).

The power path, including the policy query, is compiled only for a built-in
driver with `CONFIG_EXYNOS_ACPM` (the ACPM accessors are not exported). Otherwise
a stub logs an error and the IC stays unpowered; that branch has no ACPM
references, so a module build links.

### Expected log

```
ACPM-MFD: write policy sealed: ... g3d_rail=1 touch_rails=1 ...
sec_ts <bus>-0048: power: before 0x6c=0x2c 0x74=0x30, power-ons so far 0
ACPM-MFD: touch rail update reg=0x6c val=0x80 mask=0xc0 from ...: 0
sec_ts <bus>-0048: power: LDO35 tsp_io on: 0, 0x6c=0xac
ACPM-MFD: touch rail update reg=0x74 val=0xc0 mask=0xc0 from ...: 0
sec_ts <bus>-0048: power: LDO43 tsp_avdd on: 0, 0x74=0xf0
sec_ts <bus>-0048: boot complete after N polls: ...
sec_ts <bus>-0048: device id ...
touch selftest: power control on, power-on result 0, rails on, now 0x6c=0xac 0x74=0xf0 (read 0)
```

## 2. MAX77705 charger watchdog kick

SBoot leaves fast charge on with CNFG_00 = 0x15 (WDTEN=1). Without a kick the
charger stops at ~80 s (CHG_DTLS 0xB, seen in q34/q48). The watchdog is never
disabled; this only kicks it, like 4.9 `max77705_chg_set_wdtmr_kick()`
(`max77705_charger.c:227-235`), called from `max77705_get_charging_health()`
(`:300`), i.e. whenever the charger's HEALTH is read (see "When 4.9 kicks").

DT opt-in: `samsung,charger-wdt-kick` on `battery-monitor@36`
(`samsung,exynos9810-max77705-battery-ro`).

### The only write

`mx_chg_wdt_kick_write()` in `max77705-ro-battery.c`, defined before the
`#pragma GCC poison` block, with fixed slave 0x69, register CNFG_06 0xBD and value
`(cnfg06 & ~0x03) | 0x01`. Before it, CNFG_06 is read; CHGPROT (bits 3:2) must read
11 = unlocked, as 4.9 init leaves it (`max77705_charger.c:1008-1012`; no unlock
write is ever sent), the sample must still be younger than 20 s, and bits 7:2 must equal the
probe value; after it, read back and bits 7:2 must still match. A mismatch stops
kicking for the rest of the boot. Every other write API stays poisoned.

### Supervisor (every 10 s, on the sample taken in the same poll)

A kick is sent only if all of these hold; otherwise no kick, and the first stop
(and every later start/stop transition, max 16 messages) is logged:

| check | limit |
|---|---|
| FG + charger reads, both SoC ADC NTCs | all read in this poll, no ADC "previous value" fallback; the sample's first read < 20 s ago, checked again right before the write |
| battery NTC (ch4), charger NTC (ch3), USB connector NTC (ch1, r3) | ADC code inside its 4.9 table (not clamped), wired, read in this poll |
| battery present | FG STATUS.BST = 0 and charger INT_OK.BATP_OK or !DTLS_00.BATP_DTLS (4.9 `max77705_check_battery()`) |
| 4.9 policy (int13-fix r2/r3) | `mx_kick_t49()` runs one poll of 4.9's `sec_bat_monitor_work()` on 4.9's own state with the crownlte 4.9 DT values: temperatures (battery, charger and USB NTC), safety timer, full and recharge (tables below). No kick where 4.9 has charging off. The charger NTC alone never stops it |
| 4.9 limits | where 4.9 only limits, the charger's probe-time setting must be within the limit: low swelling and the 1st cold tier CC <= 950 mA, high swelling CC <= 1400 mA (wireless 950), mix input <= 425 mA, wireless chg_limit input <= 600 mA; swelling top-up only with CV <= 4150 mV (r3) |
| VCELL and AvgVCELL | 3000..4400 mV (CV 4350 + 50) |
| health | GOOD only: input under- or overvoltage, dead, overheat or cold stop the kick (4.9 `sec_bat_ovp_uvlo_result()` turns charging off on UV/OV) |
| charger state | CHG_DTLS a known code; no charging state (0x0-0x3) without CHGIN/WCIN |
| input (raw DETAILS_00, every sample, independent of the cable type) | CHGIN_DTLS and WCIN_DTLS not 01 (UV) or 10 (OV); CHGIN_OK with CHGIN_DTLS 11, or WCIN_OK with WCIN_DTLS 11 (4.9 `max77705_get_vbus_state()`, `max77705_get_charging_health()`). No valid input = no kick |
| CNFG_00 | WDTEN set, value unchanged since probe |
| CNFG_02 / CNFG_04 | unchanged since probe; CC <= 1500 mA, CV <= 4350 mV. chg-49 (G-CHG-CURRENT / G-CHG-CV armed): the value this driver last wrote (or the probe value), CNFG_03 and CNFG_09 too while G-CHG-CURRENT is live; CNFG_02 on CHG_CC (bits 5:0) only, OTG_ILIM (7:6) is the USB-C boost's (fix round 2); CC <= 2850 mA, input <= 3000 mA (charger-49.md) |
| CNFG_06 | CHGPROT = 11; bits 7:2 unchanged since probe (a mismatch or locked CHGPROT stops kicking for the boot) |

Shutdown (`.shutdown`) and unbind stop the kicks and all three works
synchronously; no charger register is written then, except setting CNFG_00 CHG
again if a G-CHG-RESTART left it cleared.

### When 4.9 kicks (int13-fix r3, Sol R3-S3)

r2 said "4.9 kicks on every poll". It does not. 4.9 kicks only inside
`max77705_get_charging_health()` (`max77705_charger.c:290-300`), i.e. when the
charger's HEALTH is read. In crownlte's 4.9 that is:
- `sec_bat_monitor_work()` -> `sec_bat_voltage_check()` -> `sec_bat_ovp_uvlo()`
  -> `sec_bat_ovp_uvlo_by_psy()` (`ovp_uvlo_check_type = <3>`, CHGPOLLING), on
  every monitor poll. Early exits without a kick: status DISCHARGING (no input,
  `sec_bat_voltage_check()` returns first); status FULL with charging_mode
  NONE (after the 2nd full); battery health other than GOOD/OV/UV (OVERHEAT,
  COLD, OVERHEATLIMIT, SAFETY_TIMER_EXPIRE, battery missing); `wdt_kick_disable`
  (test sysfs); battery check failed (`sec_bat_battery_cable_check()` first);
- the probe (once).

The monitor runs every 10 s while charging and awake (`polling_time = <10 30 30
30 3600>`: basic 10 s, every 3rd poll a full one), and **every 30 s in suspend**:
its alarm wakes the system while charging (`polling_in_sleep`, polling_time
CHARGING). In FULL with charging_mode NONE it wakes hourly, without a kick.

So 4.9's own watchdog does expire in its overheat/cold/safety-timer states and
after the 2nd full, and 4.9 recovers with its restart (CHG_DTLS 0x0B ->
CNFG_00 CHG off/on) at the first kick after charging resumes. This driver:
- kicks every 10 s (`KICK_PERIOD_MS`), never slower than 4.9's 10 s/30 s;
- stops kicking only where 4.9 has charging off (where 4.9 still kicks but
  holds the charger off with BUCK_OFF, i.e. swelling, the watchdog expiring is
  the same "off");
- **holds the wakeup source `max77705-chg-wdt` while it kicks** (with an input).
  The battery monitor is a plain delayed work: it does not run in suspend, and
  the int13 stack does suspend on a wall charger (deep or s2idle), so without
  it a suspend longer than ~80 s while charging ended the charge where 4.9's
  30 s alarm kicked. Cost: no system suspend while charging; the AP still uses
  its idle states, and the phone is on external power. With G-CHG-RESTART open
  it is also held while a 4.9 temperature stop waits for its recovery (4.9
  re-checks every 30 s asleep). Released without an input, after a stop, and
  at unbind/shutdown. 6.12 has no wake-capable alarm on this stack (PMIC RTC off
  in the trial DTBs), so 4.9's 30 s wake is not reproduced as such.

### The 4.9 policy (int13-fix r2/r3)

The int10 policy stopped at a charger NTC of 44.0 C and outside 10.0..41.0 C of
the battery NTC. The i13fix trial hit the charger rule at 44.1 C (batt 35.0 C,
USB 450 mA) and the watchdog ended charging in normal use. `mx_kick_t49()` now
runs 4.9's monitor sequence on 4.9's own variables (health, status,
charging_mode, swelling_mode, charging_block, the current events, mix_limit,
chg_limit, is_recharging, expired_time): every poll the voltage check's recharge;
every full poll (30 s) the safety timer expiry, temperature, swelling and full
checks; then continue_monitor (input limits, safety timer).

| 4.9 rule (`sec_battery.c`, crownlte DT) | 4.9 does | kick |
|---|---|---|
| **USB connector NTC (ch1) >= 80.0 C** (`usb_thermal_source = <2>`), kept while USB > 75.0 C (r3, Sol R3-S1) | OVERHEATLIMIT: charging off (BUCK_OFF, AFC 0 V) | stops; also stops on an unusable USB NTC reading |
| battery >= 50.0 C (wireless 45.0 C) | OVERHEAT: charging off | stops |
| battery <= 0.0 C | COLD: charging off | stops |
| recovery: USB <= 75.0 C (from the limit) and battery <= 45.0 C (wireless 40.0 C) and >= 5.0 C | GOOD; > 39.0 C or < 10.0 C enters swelling (off); full at 100 % stays off; else charging on | as 4.9 |
| battery >= 41.0 C or <= 5.0 C | swelling: charging off (BUCK_OFF), safety timer restarted | stops |
| in swelling, VCELL < 4000 mV | top-up: **CV written to 4150 mV first**, then 1400 mA (high) / 950 mA (low, wireless) until the charger reports full | **r3 (Sol R3-S2): no top-up unless the charger's CV already reads <= 4150 mV**. CV is 4350 mV here, so in the swelling zone charging resumes only when the temperature recovers. Stricter than 4.9, no write. **chg-49, G-CHG-CV armed: as 4.9** (CV 4150 mV written before the top-up's kick, 4350 mV again at 4.9's restore sites) |
| swelling ends at <= 39.0 C and >= 10.0 C | charging on | resumes |
| battery <= 15.0 C until >= 20.0 C (not in swelling) | CC 950 mA | kicks if CC <= 950 mA |
| batt >= 42.0 C and charger >= 50.0 C until batt <= 39.0 C (wired) | input 435 mA (CNFG_09 0x10 = 425 mA) | kicks if input <= 425 mA |
| wireless, batt >= 38.0 C until <= 36.0 C | input 600 mA | kicks if WCIN input <= 600 mA |
| **charger NTC alone** (`sec_bat_check_afc_temp()`, 46.0 C / 44.0 C) | limits only HV (AFC/QC) inputs or a connection that reached 14.5 W, to 1000/1700 mA (HV) or 1800/2100 mA then 1000/1700 mA | **no rule** with the gates closed: 6.12 negotiates neither, and those limits are above the CC <= 1500 mA check. **chg-49, G-CHG-CURRENT armed: programmed as 4.9** (a 5 V Rp 3.0 A source reaches 15 W) |
| safety timer (`sec_bat_time_management()`, `sec_bat_calculate_safety_time()`) | 3 h at `standard_curr` 2850 mA, scaled by the charging current (19 h at 450 mA), 1.5 h after a recharge; stands still while the screen is on (`lcd_status`); restarted by 5 full polls with a negative average current, by swelling, and by every change to NOT_CHARGING or DISCHARGING (r4, below); expired: SAFETY_TIMER_EXPIRE, CHG off until unplug | **r3/r4: implemented** (no write): stops until unplug. 4.9's arithmetic and rounding. Screen state from the display power notifier (r4) |
| input OV/UV (`sec_bat_ovp_uvlo()`, every poll) | CHGIN/WCIN OVLO, or UV on a wired input while charging (kept while the input stays low): NOT_CHARGING, CHG off; GOOD again: charging on | r4: in the 4.9 state (timer reset); the kick also stops on the raw input check |
| battery missing (`sec_bat_battery_cable_check()`) | UNSPEC_FAILURE, NOT_CHARGING, BUCK_OFF; back: charging on | r4: in the 4.9 state (timer reset); the kick stops |
| CISD battery overvoltage (`sec_bat_cisd_check()`) | VCELL > 4400 mV on 2 polls in a row while charging: VBAT_OVP, NOT_CHARGING, CHG off until unplug; while NOT_CHARGING only the detection state, which then suppresses the stop until unplug | r4/r5: implemented as 4.9's state machine (no write), audit below. The VCELL > 4400 mV check of the kick stays (immediate) |
| 2nd full (charger FULL, VCELL >= 4250 mV, capacity 100 %) | CHG off (charging_mode NONE); recharge at VCELL <= 4280 mV (4200 mV with LOW_TEMP) by CHG on, timer 1.5 h | **r3**: the charger's done state (CHG_DTLS 0x4) with the same conditions. Gate open: stops there, recharges as 4.9 (the restart sets CHG again). Gate closed: keeps kicking; the charger's own termination and restart run, and that restart is the recharge for the timer |
| unplug (DISCHARGING) | health GOOD; swelling, mix, chg_limit, recharge and safety timer reset; cold tier cleared | as 4.9 |

The r2 text here claimed a 4150 mV VCELL stop bounded a swelling top-up at CV
4350 mV. That was wrong (the charge could continue towards 4350 mV until the
watchdog expired); r3 removes that top-up instead (row above).

**Timer resets on status changes (r4, Sol R4-S4).** 4.9's
`sec_bat_set_charging_status()` (`sec_battery.c:1140-1163`) restores
`expired_time` and clears `prev_safety_time` on every change to NOT_CHARGING or
DISCHARGING. Audit of its 28 callers, effect on the timer, and here:
- temperature (OVERHEAT, COLD, OVERHEATLIMIT; `:2030`): reset; mirrored;
- safety timer expiry (`:2278/2297/2311`): reset (charging stays off until
  unplug); mirrored;
- input OV/UV (`:1296`) and back to GOOD -> CHARGING (`:1282`): reset at the
  fault; mirrored;
- battery missing (`sec_bat_battery_cable_check()`, `:1203/1222`): reset;
  mirrored;
- CISD VBAT_OVP (`:4360`, from `sec_cisd.c`): reset, off until unplug;
  mirrored; VSYS_OVP (`:4346`) comes from the charger's SYSOVLO interrupt,
  which 6.12 does not take: not mirrored (no 6.12 signal; the input and VCELL
  checks stop the kick on the related faults);
- detach / OTG cable (`:3981`, `:4027`, `:4222`): DISCHARGING, reset; the
  detach is mirrored (OTG: no charging anyway);
- recovery to CHARGING/FULL, full (`:2076/2079`, `:2507`, `:4052/4055`,
  `:1492`): no reset; mirrored (status only);
- store mode (`:3688/3694`), test modes (`:2216-2239`), the charger's STATUS
  set (`:4201`, FULL only on a CHGINT full type; crownlte uses CHGPSY), probe
  (`:6090`): not reachable on 6.12 (no store mode, no test sysfs).
So a stop for any of these and its recovery start the next charge with a full
timer, as 4.9: a daytime session followed by an overheat no longer shortens
an overnight charge.

**CISD battery overvoltage, audit against 4.9 (r5, Sol R5-S7/S8).** 4.9's
variables, each a driver field: `cisd.ab_vbat_check_count` (`t49_cisd_cnt`),
`cisd.state & CISD_STATE_OVER_VOLTAGE` (`t49_cisd_ov`, the detection state),
`is_vbatovlo` with health VBAT_OVP (`t49_vbatovlo`, `T49_VBAT_OVP`, the charging
stop), `charger_mode`/`charging_block` (`t49_chg_mode`/`t49_block`).
- **By status** (`sec_cisd.c:40-148`, every monitor poll from
  `sec_bat_get_battery_info()`): CHARGING or FULL: count VCELL > 4400 mV polls
  (0 otherwise); at 2 without the state, `POWER_SUPPLY_EXT_PROP_VBAT_OVP`
  (`sec_battery.c:4360`: is_vbatovlo, is_recharging false, charging_mode NONE,
  health VBAT_OVP, NOT_CHARGING, CHARGING_OFF), then the state. NOT_CHARGING:
  the same count; at 2 only the state, no stop; with the state set, a later
  CHARGING never stops until unplug (S8). DISCHARGING: nothing. Skipped in
  4.9 for factory mode, jig and `skip_cisd` (not on 6.12).
- **Reset sites**: the detach zeroes the count and clears the state, is_vbatovlo
  and the health (`sec_battery.c:3960-4031`; S7); every `sec_bat_set_charge()`
  other than CHARGING zeroes the count (`:993`): temperature stops (BUCK_OFF for
  overheat, CHARGING_OFF for cold), the overheat's BUCK_OFF -> CHARGING_OFF below
  4150 mV, swelling entry and the recovery into swelling (BUCK_OFF), the 2nd full,
  the swelling full and the full-at-recovery (CHARGING_OFF), timer expiry, input
  OV/UV, a missing battery (BUCK_OFF, every poll) and VBAT_OVP itself; the probe
  starts at 0. All go through `t49_set_charge()`. Two of these cannot change a
  result: the detach's explicit reset (its CHARGING_OFF zeroes the count too, in
  4.9 as here) and the overheat's buck transition (only below 4150 mV, where the
  count is 0 already).
- **Safety timer and recharge**: VBAT_OVP goes through NOT_CHARGING (timer
  restored), ends a recharge (is_recharging false, charging_mode NONE; no
  recharge check while NOT_CHARGING), and its health stops the temperature
  checks and 4.9's kicks until unplug; the attach after the unplug charges again.
  4.9 also queues one extra monitor run at VBAT_OVP; with the stop latched it
  changes no state (documented, not modelled).

**Screen state (r4, Sol R4-S5).** 4.9's `lcd_status` came from the Samsung
framework (`battery/lcd`, `BATT_EVENT_LCD`); nothing writes it on Lineage. The
driver subscribes to the sleep-2 display power notifier
(`exynos9810_display_register_notifier()`, the one the touchscreen uses; the
registration delivers the current state): on = the timer stands still, off =
it runs, as 4.9's LCD event. Without a state (the display power control
absent, failed to probe, an old DT, or no event yet) it asks
`exynos9810_display_is_on()` at each poll; while that is `-ENODEV` the state is
**unknown and treated as on: the timer never runs out**. Conservative choice:
it can never end a charge 4.9 would allow; what is lost is 4.9's never-ending
charge protection in that configuration; the charger's own termination and
CV 4350 mV still bound the charge. `battery/lcd` is now
a read-only diagnostic of that state (`1`, `0`, or `1 unknown`).

**Wakeup source clause (r4, Sol R4-S6).** With G-CHG-RESTART open, the source
is also held after a stop only for a recoverable 4.9 policy stop (temperature
or a 4.9 limit, with an input): not for a permanent kick fault (`kick_dead`,
CNFG_06 changed or CHGPROT locked), a sensor/read/register fault, the safety
timer or CISD overvoltage (until unplug), a missing battery, or the full.

`tools/testing/crownlte/kick49-test.py` compiles the driver's own functions
(`mx_kick_t49()`, `mx_kick_t49_limit()`, the timer and recharge helpers) and runs
them poll by poll against a model of 4.9's `sec_battery.c`, comparing the kick
and the safety timer value (ms) at every poll: 16 scenarios (r3; r4 adds 9:
a fresh timer after an overheat that followed 15 h of charging, the same after
cold, swelling, input UV, input OV and a missing battery, the CISD latch until
unplug, 40 h with the screen on, 40 h with no display state, 17 h on then off) (the trial case, USB
85/76/74 C, USB with a 47 C battery, a battery at 85 C alone, the swelling CV with
4350 and 4150 mV, swelling 41/39 C, the cold tier, unplug in swelling, full with
the gate closed and open, the timer expiring after 19 h, standing still with the
screen on, restarted by discharging) and 1.65 million random polls (60 long
sequences of 7500 polls that reach the timer expiry): 0 mismatches.
`kick49-mutants.sh`: 19 mutations (S1: high limit on the battery NTC, no USB
hold, recovery at the USB NTC; S2: no CV rule, the old 4150 mV proxy; timer:
screen ignored, no discharge restart, recharge 3 h, no current scaling;
cadence every poll; full stop with the gate closed; recharge 4200 mV; and the r2
set) are all caught; r4: 25 of 25 (+ temperature stop keeps the timer, no
status reset, unknown display counts, no CISD latch, UV not sticky, missing
battery ignored); r5: 30 of 30 (+ the detach keeps
the count, the detach keeps the state, NOT_CHARGING sets no state, NOT_CHARGING
stops, sec_bat_set_charge() keeps the count).

### Further 4.9 parity (int13-fix r3)

| 4.9 feature | 4.9 does | 6.12 now | harm without it | plan |
|---|---|---|---|---|
| safety timer | above | implemented (no write) | none now | done |
| end of charge | 1st full (topoff 400 mA), CHG toggled with the 2nd topoff 200 mA, 2nd full at 100 %: CHG off; recharge at 4280 mV | charger hardware termination at its probe-time topoff current and timer (CNFG_03) and its own restart (CNFG_01); kick stop at 4.9's full with G-CHG-RESTART open | no overcharge: CV 4350 mV bounds the cell, the charger terminates and restarts by itself; the restart threshold may differ from 4.9's 4280 mV | **chg-49 (G-CHG-CURRENT armed): topoff 200 mA (4.9's 2nd full) from the start**; the 1st-full stage is not reproduced (charger-49.md section 3) |
| SIOP (`siop_level` from the framework) | below 100: wired CC <= 1800 mA, input <= 1200 mA (`siop_input_limit_current`), level 0 the DT minimum; wireless 1000/500/0 mA | none (no `siop_level` attribute; behaves as level 100) | none on 6.12's inputs: CC <= 1500 mA (kick check) is under 1800 mA, and USB input is 450 mA; an input above 1200 mA at a low SIOP level would charge harder than 4.9 (heat, not overcharge) | **chg-49 (G-CHG-CURRENT armed): `battery/siop_level` (0..100) with 4.9's wired limits, mix off and stop_timer below 100** (writable only with the gate armed) |
| store mode (`store_mode` sysfs, retail demo) | charge between 60 and 70 % (or 70/80): CHG off / BUCK_OFF above, CHG on below | none (no attribute; never in store mode) | none (normal charging) | the CHG-off half is a kick stop, the resume needs G-CHG-RESTART, BUCK_OFF needs **G-CHG-MODE** (CNFG_00 mode): later, with an attribute |
| slate mode (`batt_slate_mode`, factory/test) | BUCK_OFF (no input power) | none | none | **G-CHG-MODE** |
| swelling CV 4150 mV | CV written before a swelling top-up | no top-up in the swelling zone (stricter) | none (less charge at >= 41 C or <= 5 C until the temperature recovers) | **G-CHG-CV (chg-49, trial DTB only)**: CV 4150 mV in swelling, back to 4350 mV after, as 4.9 |
| input / charging current per cable (4.9 cable-info, Rp, AICL, mix, charger NTC) | SDP 475/550, CDP 1500/1500, DCP 1800/2100, Rp 3.0 A 3000/2850, HV 1650/2850 mA ... | SBoot's values (SDP trial: 500/450 mA) | slower charging than 4.9 on a wall charger | **G-CHG-CURRENT (chg-49, trial DTB only)**: 5 V parity; 9 V table behind `samsung,chg-hv-input`, no HV negotiation yet (charger-49.md) |

### Recovery after the watchdog expired: owner gate G-CHG-RESTART

A stop longer than ~80 s expires the watchdog (CHG_DTLS 0x0B); a kick does not
restart charging. 4.9 does, in `max77705_get_charging_health()`
(`max77705_charger.c:343-349`): CHG_DTLS 0x08 or 0x0B while charging ->
`max77705_set_charger_state()` off, then on (CNFG_00 bit 0 CHG; its float-voltage
write in between rewrites the unchanged CV). With the gate open
(`samsung,charger-wdt-restart` next to `samsung,charger-wdt-kick`), the driver does
the same right after an allowed kick (and, r3, for 4.9's recharge after its
full, which 4.9 does by setting CHG again): CHG_DTLS read after the kick, CNFG_00 must
equal its probe value (CHG set), CHG cleared and read back, CHG set and read back
equal to the probe value. If setting CHG again fails, the CHG-on stays owed
(int14 r5, Sol R4-S1): it is retried only in a poll whose kick check passed on a
fresh valid sample, i.e. when 4.9 would charge (temperature, swelling, USB
connector, CISD, safety timer, battery present, input, limits), never during a
4.9 stop, where CHG stays cleared until the stop ends. A confirmed unplug moves
the owed CHG-on to the next attach (4.9 re-initialises charging there). At unbind
and shutdown it is set only when the last poll's check passed, never after a
chg-49 safety stop or with a permanent kick fault; otherwise CHG stays
cleared, as 4.9 leaves it (it clears CHG at remove and shutdown; chg-49 fix
round 6: no exception for an input that reads absent, which is below UVLO, not
disconnected). 4.9's whole shutdown value (CNFG_00 0x04, the mode bits) is
G-CHG-MODE's, closed. Every attempt and failure is logged; the
selftest line shows `restarts=<ok>/<failed>`.

4.9 needs this restart itself: its own watchdog expires in its overheat, cold
and safety-timer states and after the 2nd full, where it does not kick.

**The gate is OPEN from int14 r4, per the owner on 2026-11-15** ("Open it
(Recommended)": behave like 4.9, charging restarts by itself once the temperature
recovers, with read-back and retries so it never leaves charging off).
`exynos9810-crownlte-g-chg-restart.dtsi` sets `samsung,charger-wdt-restart` on
`battery-monitor@36` in the int14 daily and trial DTBs (and so in `-rtc` and
`-nfcbl`); integration-14.md section 14. DTBs before int14 r4 keep it closed.

With it open, a restart (2 CNFG_00 writes: CHG off, CHG on, each read back) happens
only after a real stop, at the first allowed kick:
- 4.9's full (the kick stops there), then 4.9's recharge at VCELL <= 4280 mV
  (4200 mV in the cold tier);
- a temperature, swelling or USB-connector stop longer than ~80 s (the watchdog
  expired, CHG_DTLS 0x0B), at the recovery; the safety timer or CISD stop after
  the replug; a watchdog that expired before the driver kicked (for example
  between the bootloader and the first kick);
- CHG_DTLS 0x08 at a kick (4.9's own condition).
In normal charging (kicks every 10 s, CHG_DTLS 0x0-0x4) there is no restart write.
A charger that stays at 0x0B after a restart is restarted again at every kick, as
4.9 does at every health poll. **int14 r4/r5:** while a failed CHG-on is owed, the
wakeup source is held so the next poll that allows charging sets CHG again: only
while the last confirmed input (valid samples; failed samples keep it) is plugged,
not after a confirmed unplug (Sol R4-S2), not with a permanent kick fault, not in
the safety-timer or CISD stop (until unplug), not with an input over/undervoltage
and not at 4.9's full (as R4-S6). The kick check accepts CNFG_00 with CHG cleared
only while this driver owes that CHG-on; the CHG-on runs before the kick of that
poll, so nothing kicks a charger with CHG cleared.
`tools/testing/crownlte/kick49-test.py` (r4) runs the driver's own restart code on
stub registers, every scenario with both gate values; see integration-14.md
section 14.

With the gate closed (DTBs before int14 r4), the temperature recovery matches 4.9
only for stops shorter than ~80 s; after a longer one (an overheat, cold or
swelling period) charging needs a replug (as after 4.9's safety timer anyway), the
end of charge is the charger's own, and the driver says so once: `watchdog had
already expired (chg_dtls b); a kick does not restart charging (4.9 restarts it:
owner gate G-CHG-RESTART, closed)`.

### Owner gates G-CHG-CURRENT and G-CHG-CV (chg-49)

Owner decision 2026-11-16 ("Match 4.9"): both open for testing; G-CHG-MODE
stays closed. `samsung,chg-current` (sub-switch `samsung,chg-hv-input`) and
`samsung,chg-cv` on `battery-monitor@36`, only with the kick, armed in the
trial DTB `romram-v23a-int14-chg49-5v` (`exynos9810-crownlte-g-chg-49.dtsi`);
the daily DTB stays closed until the hardware trials pass.
`Documentation/crownlte/charger-49.md` has the 4.9 parity spec, the writes
(one field of CNFG_09/02/03/04 each, every managed register verified before
anything is applied, re-read before and read back after each write; on any
mismatch or failure a fallback that only lowers (never above the conservative
values or 4.9's limits, the swelling CV kept); if no safe state can be verified
no kick and, with G-CHG-RESTART open, CNFG_00 CHG cleared at once; fix round 2:
a failure that was only an I2C transfer error gets a bounded, verified
recovery (3 attempts in ~60 s, charging off meanwhile, one CHG-on under the
shared lock only where every limit of the kick check holds, closed gates
included, and the input is still there, then decreases only), anything else
latches until a reboot; fix round 3: a boost on at probe keeps CNFG_00
unaccepted until the boost is off and the reference is verified, then
charging resumes), the
shared CHG_CNFG lock and field ownership with the USB-C boost (CNFG_00
OTG|BOOST and CNFG_02 OTG_ILIM are G-OTG's; every CNFG_02 and chg-49 CNFG_00
read-modify-write under `exynos9810_max77705_chg_cnfg00_lock()`; decreases
only while the boost is on), the policy interplay (no raise while 4.9 has
charging off, the kick's battery/input checks fail, the USB-C status is
unreadable or the input sags; decreases at once; a confirmed unplug to the
conservative values and 4350 mV; Rp changes and AICL as 4.9, also on a
sagging input), the self-test and the tests (chg49-test, chg49-mutants).

| gate | status | registers |
|---|---|---|
| G-CHG-CURRENT (5 V parity) | open for testing (trial DTB only) | CNFG_09 CHGIN_ILIM, CNFG_02 CHG_CC, CNFG_03 TO_ITH |
| G-CHG-CURRENT 9 V sub-switch | trial DTB `-chg49-hv` only; inert: no HV negotiation in chg-49 | as above, 4.9's 9V_TA values |
| G-CHG-CV | open for testing (trial DTB only) | CNFG_04 CHG_CV_PRM, 4350 / 4150 mV only |
| G-CHG-MODE | closed (owner) | CNFG_00 mode / BUCK: never written by chg-49 (only CHG, bit 0, through G-CHG-RESTART's writer: the safety stop and the recovery's CHG-on) |

### Expected log

```
max77705-ro-battery ...-0036: charger wdt kick enabled: CNFG_06 xx at probe, every 10000 ms while 4.9 would charge (off: batt >= 50.0 C until <= 45.0 C, <= 0.0 C until >= 5.0 C, USB NTC >= 80.0 C until <= 75.0 C, swelling >= 41.0 C / <= 5.0 C until 39.0..10.0 C, safety timer; no charger-NTC stop), 3000..4400 mV, CV <= 4350 mV, CC <= 1500 mA; awake while kicking; charger restart (G-CHG-RESTART) OPEN
max77705-ro-battery ...-0036: charger wdt kick: started (batt 30.1C chg 31.0C vcell 3950mV cv 4350mV cc 450mA chg_dtls 1 cc)
battery selftest: charger wdt kick on: kicking, kicks=11 stops=0 restarts=0/0 (G-CHG-RESTART open) last kick 3000 ms ago
battery selftest: ... writes=11 (CNFG_06 WDTCLR kicks and G-CHG-RESTART CNFG_00 CHG off/on only) ... chg_cnfg_changed=0 ... -> PASS
```

(int14 r4, the gate open. Before r4: `charger restart (G-CHG-RESTART) closed`,
`restarts=0/0 (G-CHG-RESTART closed)`, `writes=11 (CNFG_06 WDTCLR kicks only)`.)
After a real stop, and only then:

```
max77705-ro-battery ...-0036: G-CHG-RESTART: charger restarted after CHG_DTLS b (4.9 set_charger_state off/on), restarts=1
```

`writes` = kicks + 2 per restart (+ 1 per owed CHG-on); never a
`G-CHG-RESTART: ... failed` line.

The self-test compares CNFG_06 with bits 1:0 masked while kicking (WDTCLR is a strobe).


## 3. Hardware owner gates opened for testing (integration 15, owner decision 2026-11-16)

Each gate: its own trial pack, a Sol review and an attended fail-safe hardware test (ROM-RAM
RUN-SHEET section "int15") before it reaches the daily DTB, which stays int14 r6's until then
(integration-15.md).

| Gate | DT property (node) | Writes it allows | Armed dtsi | Self-test switch | Status |
|---|---|---|---|---|---|
| G-HAPTIC | `samsung,g-haptic-armed` (`pmic@66/haptic`) + PWM node | MAX77705 0x66 MAINCTRL1 BIASEN, MCONFIG LRA/EN/DIVIDER; PWM timer 1 (`samsung,tcfg-init`); gpg1-7 boost line | `hw1-haptic-armed` | `samsung,haptic-selftest` | trial `int15-haptic`, `int15-gates`; daily closed |
| G-LED | `samsung,g-led-armed` (`pmic@66/rgb`) | 0x66 LEDEN, LED1-3BRT, LEDRMP, LEDBLNK | `hw1-led-armed` | `samsung,led-selftest` | trial `int15-led`, `int15-gates`; daily closed |
| G-SD | `samsung,sd-rail-update` (`s2mps18-pmic`) | S2MPS18 LDO31 0x68 on/off (vsel 0x28), LDO2 0x4A on/off and vsel 0x28/0x00 only (4.9), through the sealed ACPM policy | `hw3-sd-armed` (+ UHS caps) | `samsung,sd-rail-selftest` (`/sd-rails`) | trial `int15-sd`, `int15-gates`; daily closed (no SD host, as int14) |
| G-OTG | `samsung,g-otg-armed` (`muic@25`) | charger 0x69 CNFG_00 OTG\|BOOST, CNFG_02 OTG_ILIM, CNFG_08 FSW, CNFG_12 DISKIP (snapshot restored) | `hw4-usb-armed` | `samsung,otg-selftest` | trial `int15-otg`, `int15-gates`; daily closed |
| G-USBC-IRQ | `samsung,g-usbc-irq-armed` + `interrupts-extended` gpa1-6 (`muic@25`) | 0x25 CC_INT_M, PD_INT_M; 0x66 INTSRC_MASK (saved and restored exactly); UIC_INT_M APCmdResI only for a registered event consumer (none in int15) | `hw4-usb-armed` | (with G-OTG) | as G-OTG |

Interactions with section 2: the boost and the G-CHG-RESTART CHG write share the **shared
CHG_CNFG lock (CNFG_00, CNFG_02)** (`exynos9810_max77705_chg_cnfg00_lock()`; field ownership:
CNFG_00 mode bits OTG/G-CHG-MODE side, CHG bit the restart/safety stop; CNFG_02[7:6] OTG,
[5:0] the charger; integration-15.md section 2.5); during an OTG session the charger watchdog is not
kicked (CNFG_00/02 differ from probe, and there is no input), as on 4.9. The MCU event latches
(UIC/CC/PD/VDM_INT) belong to the USB-C driver alone; a later charger consumer (AFC/QC/PD, chg-49)
attaches through its event hook (integration-15.md section 2.5), never as a second reader.
Still closed: G-NFC-FW, G-NFC-PWR, G-CHG-MODE, G-PD-FW (and G-CHG-CURRENT/CV, track chg-49).

## Test DTB

`panel-bright-work/dtb/exynos9810-crownlte-romram-power.dtb` = ROM-RAM v18 plus
`samsung,touch-rail-update` on `s2mps18-pmic`, `usi@104b00c0`, `i2c@104b0000` and
`touchscreen@48` enabled with `samsung,acpm-touch-power` and
`samsung,touch-selftest`, and `samsung,charger-wdt-kick` on `battery-monitor@36`.

## Open points

* The charger watchdog period (~80 s) is inferred from logs, not from a datasheet.
* Option A only keeps the charging state; on a 500 mA SDP port the battery still
  drains (decision 3, "net charge").
* With no valid input there is no kick. Whether the charger watchdog keeps
  running while unplugged is unknown; if it expires then, charging stays off
  after a replug unless G-CHG-RESTART is open (int14 r4: the first kick after
  the replug restarts it).
* If SBoot leaves CHGPROT locked, there is no kick at all (and no charging past
  the watchdog); the first trial log shows CNFG_06 at probe.
* LDO35 mode 0b10 is "on while PWREN_MIF" (4.9 parity); harmless while 6.12 has
  no suspend.
