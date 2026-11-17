# crownlte chg-49: charging currents and float voltage as 4.9 (G-CHG-CURRENT, G-CHG-CV)

Branch crownlte-chg-49 from crownlte-integration-14 f7647c1e7 (int14 r6).
Owner decision 2026-11-16, "Match 4.9": open G-CHG-CURRENT (4.9's input and
charging currents, including fast charging) and G-CHG-CV (the 4.15 V swelling
float voltage and the return to 4.35 V). G-CHG-MODE (store and slate modes,
BUCK_OFF) stays closed. G-CHG-RESTART is open since int14 r4. Wireless
charging (G-WPC) is not part of this work.

Status: build-only. Both gates are armed only in the new trial DTBs; the int14
daily DTB is unchanged.

Sources: 4.9 is `/root/crownlte-hid-kernel` on gekko (the owner's running
kernel): `drivers/battery_v2/sec_battery.c`, `max77705_charger.c`,
`drivers/muic/max77705-muic.c`, `max77705-muic-afc.c`, `drivers/ccic/max77705_pd.c`,
`max77705_cc.c`, the crownlte eur_open DT (`battery`, `cable-info`,
`max77705-charger` nodes) and `out/.config`. Line numbers below are from that
tree.

## 1. What 4.9 programs on this phone (parity spec)

### 1.1 Charger registers and their encodings

| register (0x69) | field | 4.9 writer | encoding |
|---|---|---|---|
| CNFG_09 0xC0 | CHGIN_ILIM bits 6:0 | `max77705_set_input_current()` (`:677-718`) | `mA / 25 - 1` (floor), at most 3200 mA; reads `(code + 1) * 25`, 100 mA for codes <= 3 |
| CNFG_02 0xB9 | CHG_CC bits 5:0 | `max77705_set_charge_current()` (`:720-747`) | `mA / 50`, at most 3150 mA; reads `code * 50`, 100 mA for codes <= 2 |
| CNFG_03 0xBA | TO_ITH bits 2:0 | `max77705_set_topoff_current()` (`:774-791`) | `(mA - 150) / 50`, 150..500 mA |
| CNFG_04 0xBB | CHG_CV_PRM bits 5:0 | `max77705_set_float_voltage()` (`:250-272`) | <= 4200 mV: `(mV - 4000) / 50`; above: `(mV - 4200) / 10 + 4`. 4350 mV = 0x13, 4150 mV = 0x03 |
| CNFG_00 0xB7 | MODE, CHG, BUCK | `max77705_set_charger_state()`, `_set_buck()` | G-CHG-RESTART (CHG only); BUCK_OFF and the mode are G-CHG-MODE |

The battery driver calls them through power_supply properties: CURRENT_MAX
(input), CURRENT_NOW (charging current, wired), CURRENT_FULL (topoff),
VOLTAGE_MAX (float voltage). After an input write 4.9 also sends the USB-C
firmware the AUTOIBUS-off opcode (OPCODE_SAMSUNG_FW_AUTOIBUS 0x57, data 0x01)
when DETAILS_00 bit 7 (AUTOIBUS) reads 0, i.e. when the USB-C MCU and not the
charger sets the input limit (`:713-714`, `:1452-1453`). On the int14 trials
DETAILS_00 read 0xE0 (AUTOIBUS = 1, the charger owns the limit).

### 1.2 Charger initialisation (4.9 probe, `max77705_charger_initialize()` `:996-1100`)

CNFG_06 unlock; CNFG_01 fast-charge timer off, restart threshold off,
pre-qualification off, RECYCLE_EN on; CNFG_02 OTG_ILIM 900 mA (the owner's
`CONFIG_CHARGER_MAX77705_OTG_LIMIT`); B2SOVRC; CNFG_03 TO_ITH 150 mA, TO_TIME 30
min, SYS_TRACK off; CNFG_04 4350 mV; CNFG_12 VCHGIN_REG / WCIN_REG 4.5 V;
CNFG_07 FMBST and FGSRC (JIG); CNFG_00 WDTEN; PMIC MAINCTRL1 active discharge;
CNFG_09 CHG_EN; CNFG_11 VBYPSET 5.0 V; CNFG_08 FSW 1.5 MHz; CNFG_12 auto skip.
At shutdown 4.9 writes CNFG_00 = 0x04 and CNFG_09 = 0x0F.

### 1.3 Input and charging current per cable type (DT `cable-info`)

| 4.9 cable (number) | how 4.9 gets there | input mA | charging mA |
|---|---|---|---|
| USB (4) | BC1.2 CHGTYP SDP | 475 | 550 |
| USB_CDP (5) | CHGTYP CDP | 1500 | 1500 |
| TA (3) | CHGTYP DCP; also SDP/CDP with PRCHGTYP 1..5 (Samsung 2 A, Apple 0.5/1/2 A/12 W) = UNOFFICIAL_TA | 1800 (default_input_current) | 2100 (default_charging_current) |
| TIMEOUT (30) | DCD timeout on an SDP, or VBUS without a BC1.2 result and no CC attach | 500 | 500 |
| 9V_TA (6) / 9V_ERR (7) / 9V_UNKNOWN (8) | AFC or QC 2.0 at 9 V | 1650 | 2850 |
| 12V_TA (9) | not on crownlte (no 12 V request) | 1650 | 2150 |
| HV_TA_CHG_LIMIT (26) | AFC/QC charger held at 5 V | 2000 | 1800 |
| PDIC (19) | USB PD contract | the selected PDO's max current | PDO power / 4.35 V, at most 2850 |
| PREPARE_TA (2), OTG (21), LAN_HUB, POWER_SHARING | | 500 | 500 |
| NONE (1) | detach | 475 | 550 |
| wireless types | G-WPC, not here | | |

USB-C Rp (`sec_bat_set_rp_current()` `:5184-5227`), at the attach of a USB or
TA cable from a source that is not PD (the CC MCU's CCIStat, CC_STATUS0 bits
5:4, while we sink): Rp 3.0 A -> 3000 / 2850 mA (2850 = max_charging_current);
Rp 1.5 A -> 1500 / 1500 mA; Rp default -> the table (USB 475/550 or, if the USB
gadget reported SuperSpeed, 900/900; TA 1800/2100). It also clears
aicl_current and max_charge_power.

### 1.4 `sec_bat_set_charging_current()` (`:773-945`), in order

1. the table value of the cable (with the Rp change), or `aicl_current`;
2. mix limit (wired, siop_level >= 100): battery >= 42.0 C and charger NTC
   >= 50.0 C until battery <= 39.0 C: input = 4350 * 450 / (V * 90) / 10, at
   most 450 mA: 435 mA at 5 V (CNFG_09 0x10 = 425 mA), 241 mA at 9 V. It sets
   SKIP_HEATING_CONTROL, so step 3 does not run in the same call;
3. charger NTC (`sec_bat_check_afc_temp()` `:563-613`, siop_level >= 100): an
   HV cable at >= 46.0 C: 1000 / 1700 mA (chg_limit); a connection whose
   max_charge_power reached 14.5 W (5 V x 3000 mA with Rp 3.0 A; PD >= 15 W)
   at >= 46.0 C: 1800 / 2100 mA at the trigger, then 1000 / 1700 mA while above
   44.0 C; back to the table at <= 44.0 C. For HV cables `sec_bat_change_vbus()`
   runs first (siop below 100 or the full: 5 V);
4. siop_level below 100 (`sec_bat_get_charging_current_by_siop()` `:306-366`):
   wired charging current <= 1800 mA, input <= 1200 mA (HV 500 mA, PD 6 W / V);
   minimum_charging_current_by_siop_0 is not in the crownlte DT;
5. the AFC transition: input pre_afc_input_current 500 mA while
   SEC_BAT_CURRENT_EVENT_AFC is set;
6. topoff: full_check_current_1st 400 mA, 2nd 200 mA in charging_mode 2ND;
7. swelling: LOW_TEMP_SWELLING charging current <= 950 mA (topoff 200), HIGH
   <= 1400 mA (topoff 200), the 1st cold tier (LOW_TEMP, <= 15.0 C until 20.0 C)
   <= 950 mA;
8. writes: input, then charging current (both only if one changed), then the
   topoff; max_charge_power = max(max_charge_power, V * input).

4.9 calls it from continue_monitor (every full monitor poll, 30 s, and the
polls that end early), at a cable change, a siop_level write, the AICL notify,
an Rp change and the PD power-ready event. Between those calls the values stand.

### 1.5 Float voltage (G-CHG-CV)

4.9 writes VOLTAGE_MAX (`sec_battery.c`):
- swelling top-up (in swelling with charging blocked and VCELL < 4000 mV):
  4150 mV first, then charging on (`:1626-1632`);
- swelling ends (<= 39.0 C and >= 10.0 C): 4350 mV, charging on (`:1611-1618`);
- recovery from NOT_CHARGING into normal charging: 4350 mV (`:2096-2100`);
- cable change to a no-charge cable (detach), or from one with swelling NONE:
  4350 mV (`:3909-3920`).
Entering swelling and the swelling reset at NOT_CHARGING do not write it: after
a top-up and an overheat the CV stays 4150 mV until one of the sites above.
Battery age steps (`sec_bat_aging_check()`, CONFIG_BATTERY_AGE_FORECAST, DT
age_data 4350/4330/4310/4290/4240 mV by cycles) need `batt_cycle`, which only
the Samsung framework writes (battery/battery_cycle sysfs); on Lineage it stays
-1 and the step never changes. To confirm on the phone's running 4.9:
`cat /sys/class/power_supply/battery/battery_cycle`.

### 1.6 AICL (`max77705_aicl_isr_work()` `max77705_charger.c:1993-2069`)

For wired inputs that are not HV (the AICL interrupt is disabled for HV
cables): while CHG_INT_OK.AICL_OK (bit 7) is clear, the input limit goes down
REDUCE_CURRENT_STEP 100 mA every AICL_WORK_DELAY 100 ms, to MINIMUM_INPUT_CURRENT
300 mA at least; at the end the battery driver takes the value as aicl_current
(and max_charge_power = 5 V * aicl). It is cleared at the next cable change.

### 1.7 HV negotiation (what the 9 V sub-switch would need)

- AFC (`max77705-muic.c:1444-1450`, `:1906-1918`, `max77705-muic-afc.c`): on a
  DCP (ATTACHED_DEV_TA), 500 ms after the attach, the MUIC sends the USB-C MCU
  COMMAND_AFC_RESULT_READ (0x21) with tx byte 0x46 (9 V; 0x08 = 5 V). The answer
  comes back through the MCU's APCmdResI interrupt (`max77705_usbc.c:2347`) and
  `max77705_muic_handle_detect_dev_afc()`: result 0 with VBADC in the 7.5-10.5 V
  range = AFC 9 V (cable 9V_TA); results 1..9 cover no CHGIN, not an HV DCP,
  retries (3), and the MPNACK path to QC 2.0 (COMMAND_QC_2_0_SET 0x22, DP/DN
  drive 0x09 = 9 V, 0x04 = 5 V). The battery driver drops the input to 500 mA
  (pre_afc_input_current) before every voltage change and raises it after.
  On a VBUS-low detach after an HV check it runs a Maxim workaround: PMIC 0xFE
  = 0xC5 (TKEY unlock), debug-address reg 0x0F = 0x04 then 0x00, PMIC 0xFE =
  0x00 (`max77705-muic.c:1149-1164`).
- 5 V again: siop_level below 100 while charging, or after the full
  (vbus_chg_by_full) (`sec_bat_change_vbus()` `:489-561`).
- USB PD (`max77705_pd.c`): the MCU negotiates PDO 1 (5 V) itself; 4.9 reads the
  source capabilities (OPCODE_CURRENT_SRCCAP 0x30), builds pd_list (fixed PDOs
  up to 9 V), and `sec_bat_check_pdic_temp()` steps pd_index up one PDO per
  charging-current call while the charger NTC is below 46.0 C (down while above)
  through `select_pdo()` (OPCODE_SRCCAP_REQUEST 0x32), waiting for PSRDY
  (PD_STATUS1 bit 4). No PPS (fixed PDOs only).

## 2. What chg-49 does on 6.12

`drivers/power/supply/max77705-ro-battery.c`. Every write is in the kick's
monitor poll (10 s) under the driver lock, right after the 4.9 policy step
`mx_kick_t49()`, or in the AICL step work.

### 2.1 DT (owner gates, closed by default)

On `battery-monitor@36`, only with `samsung,charger-wdt-kick`:

| property | gate | effect |
|---|---|---|
| `samsung,chg-current` | G-CHG-CURRENT | CNFG_09 / CNFG_02 / CNFG_03 per 4.9 (sections 1.3, 1.4, 1.6); battery/siop_level writable |
| `samsung,chg-hv-input` | G-CHG-CURRENT 9 V sub-switch | with an input already at 9 V (VBYP > 7.5 V on two samples in a row), 4.9's 9V_TA values instead of the conservative values. No HV request exists in this build |
| `samsung,chg-cv` | G-CHG-CV | CNFG_04 4150 / 4350 mV per 4.9 (section 1.5) |

`exynos9810-crownlte-g-chg-49.dtsi` (chg-current + chg-cv) and
`exynos9810-crownlte-g-chg-49-hv.dtsi` (chg-hv-input); trial DTBs
`exynos9810-crownlte-romram-v23a-int14-chg49-5v.dts` (int14 r6 trial +
g-chg-49.dtsi) and `-chg49-hv.dts` (+ the sub-switch). The int14 daily DTB and
the existing int14 trial DTBs do not change.

At probe, G-CHG-CV is armed only with CNFG_04 exactly 4350 mV (every CV write
is 4350 or 4150 mV, never above the probe value); otherwise it stays closed for
the boot and the log says why. The probe currents do not limit the arming:
they are never written back as such (fix round 1, Sol R1-S2), only used as a
ceiling of the conservative values.

### 2.2 The writes

`mx_chg49_write()` is defined before the `#pragma GCC poison` block, next to the
kick and restart writes. It writes one field of one of four registers and
refuses anything else: CNFG_09 bits 6:0 <= 0x77 (3000 mA), CNFG_02 bits 5:0 <=
0x39 (2850 mA), CNFG_03 bits 2:0 <= 0x05 (400 mA), CNFG_04 bits 5:0 = 0x13 or
0x03. CNFG_00 is never written by these gates (G-CHG-MODE stays impossible).

`mx_chg49_set()`: read the register; the bits chg-49 owns there must equal
the value this driver expects (the probe value, or its own last verified
write), else "register changed outside this driver"; write the field, every
other bit as just read; read back; the read-back must equal the byte written.
CNFG_02 is shared with the USB-C boost (fix round 2, Sol R2-S7, section 2.7):
chg-49 owns CHG_CC (bits 5:0) only, compares and writes nothing else there,
and holds the shared CHG_CNFG lock from the read through the read-back. A
write that was sent but not read back is remembered (`c49_try[]`): it may
have reached the register, and the recovery (2.8) accepts it. The sample
takes only verified read-backs (Sol R1-S1).

Before anything is applied, every register chg-49 manages, armed or not
(CNFG_02/03/04, and CNFG_09 while the charger owns it), must hold what the
driver expects (`mx_chg49_verify()`, Sol R1-S1). A mismatch, or any write or
read-back failure, calls `mx_chg49_fail()` (Sol R1-S2):
- every armed input limit and charging current down (never up) to at most
  min(the conservative values, the current 4.9 target for this cable and
  state); the CV down to at most 4.9's present float voltage (a swelling
  4150 mV is kept); the topoff as it is; each write read back;
- the bits outside the fields, and every field of a closed gate, must still be
  the probe values (CNFG_02 OTG_ILIM excepted: the boost's, 2.7);
- from then on chg-49 only lowers (`c49_dead`): every later target is capped
  at the conservative values and no field rises, also not at an unplug; the
  kick runs on int14's checks (CC <= 1500 mA);
- if any of that cannot be verified (a read fails, a write fails, a foreign bit
  or a changed closed field), `mx_chg49_unsafe()`: no kick and, with
  G-CHG-RESTART open (int14 r4 on), CNFG_00 CHG cleared at once (CHG-off:
  field only, the byte just read with bit 0 cleared, under the shared
  CHG_CNFG lock from the read to the read-back, whatever the boost's OTG|BOOST
  bits hold; 2.7), read back: charging ends in that poll; a CHG-off that
  failed on a transfer error is tried again at every poll. A failure that was
  only an I2C transfer error gets the bounded recovery (2.8); anything else
  (a value read that this driver did not write, a read-back that is not the
  byte written, a changed closed field) latches: no kick and no CHG-on for
  the rest of the boot (not at unbind/shutdown either), the wakeup source
  released. With G-CHG-RESTART closed every failure latches, and the charger
  keeps its present settings until its watchdog expires (~80 s, inferred from
  the q34/q48 logs) and stays off until a reboot; the log says which.

The conservative values (`mx_c49_cons()`) are never above the probe values
and never above the lowest 4.9 wired caps: input 425 mA (the mix limit,
CNFG_09 0x10), charging current 500 mA (TIMEOUT); topoff at most 4.9's 200 mA
(fix round 2: the probe topoff can be outside 4.9's range, up to 500 mA, which
the writer refuses, so a change from a programmed type to these values fell
back). They are below every 4.9 cap for any cable and state.

Order inside a poll: CV first (4.9 writes the swelling float voltage before it
turns charging on), then input limit, charging current, topoff (4.9 order).

### 2.3 When it writes (the policy interplay)

`mx_chg49_step()` first checks CNFG_00 field by field (fix round 2, Sol
R2-S7): OTG|BOOST (bits 3 and 1) are the USB-C boost's, every other bit must
be this driver's (the probe value, or it with CHG cleared while
G-CHG-RESTART owes the CHG-on), else hands off for that poll. While the boost
is on, decreases only (no raise, no AICL start): the swelling CV and a lower
limit still apply, as WCIN can charge while CHGIN sources.

`mx_kick_check()` now runs: sensor checks; the 4.9 policy step; then

- 4.9 has charging off (`mx_kick_t49()` returned a stop): `mx_chg49_step(...,
  false)`: decreases only;
- else the kick's battery/input checks (`mx_kick_batt_input()`: present, VCELL
  3000..4400 mV, health, BATP, a known charger state, a valid input); the step
  raises only when they pass;
- then the register checks of the kick, now against the expected values:
  CNFG_02/04 always, CNFG_03/09 while G-CHG-CURRENT is live (CNFG_09 only while
  AUTOIBUS = 1), CC <= 2850 mA (1500 mA with the gate closed or fallen back),
  CV <= 4350 mV, input <= 3000 mA, then 4.9's limit check
  (`mx_kick_t49_limit()`, unchanged: swelling, cold tier, mix, wireless).

The owner's rule, "no current increase while the policy forbids charging",
holds for every field including the CV: a raise waits for the first poll in
which 4.9 charges and the kick's checks pass, and is written before that poll's
kick. A decrease is written at once. A confirmed unplug (no input and BC_STATUS
readable with VBUSDET clear) writes the conservative values and CV 4350 mV (4.9
writes 475/550 mA and 4350 mV at the detach).

The target follows 4.9's call sites: it is recomputed when the poll reached
4.9's continue_monitor (the full polls, 30 s, and the early exits), at a type
change, an Rp change, a siop_level change or an AICL change; between those the
last target stands (section 1.4, last paragraph). A type change clears AICL,
max_charge_power and chg_limit (4.9's cable work); an Rp change on a USB or TA
cable clears AICL and max_charge_power and recomputes in the same poll (4.9
`sec_bat_set_rp_current()`, Sol R1-S4).

An unreadable USB-C status (BC_STATUS, CC_STATUS0 or PD_STATUS1), and an input
that is gone without a confirmed unplug (VBUS present or unreadable), are
"unknown" (Sol R1-S3): the conservative values at once, decreases only, no type
change and no reset of 4.9's state; the target is recomputed once the status
is readable again. A source that sags (CHGIN_DTLS 01 with VBUS still detected,
whether CHGIN_OK stays or drops; Sol R1-S5) is no detach either: the cable is
classified from the USB-C status as a wired input, a new cable gets its own
limits, writes are decreases only, and AICL steps down (2.5).

### 2.4 Cable types (`mx_chg49_type()`)

| this driver | from | values |
|---|---|---|
| USB | BC CHGTYP SDP | 475 / 550 mA; Rp 1.5 A 1500/1500, Rp 3.0 A 3000/2850 |
| USB_CDP | CHGTYP CDP | 1500 / 1500 mA (4.9 applies no Rp to CDP) |
| TA | CHGTYP DCP, or SDP/CDP with PRCHGTYP 1..5 | 1800 / 2100 mA; Rp as USB |
| TIMEOUT | SDP with DCDTMO, or VBUS without a BC1.2 type | 500 / 500 mA |
| 9V_TA | VBYP > 7.5 V twice (sub-switch armed) | 1650 / 2850 mA |
| PD | PD_STATUS1 PSRDY | conservative values (the PDO list is not read) |
| wireless | WCIN | conservative values (G-WPC) |
| 9 V without the sub-switch | | conservative values |
| unknown | USB-C status unreadable, or no input without a confirmed unplug | conservative values, decreases only |

Topoff is 200 mA for every type the driver programs (4.9's 2nd full and
swelling topoff, section 3). The 4.9 limits of section 1.4 apply as written
there; siop_level is the 4.9 attribute (`battery/siop_level`, 0..100, other
values 100), writable only with G-CHG-CURRENT armed (`-EPERM` otherwise, so the
daily kernel keeps int14's policy). Below 100 it also sets 4.9's stop_timer
when charging starts (`sec_bat_set_charging_status()` `:1145-1147`) and turns
the mix limit off, in the 4.9 policy step shared with the kick.

### 2.5 AICL (`mx_aicl_work()`)

The step queues it (100 ms) on a programmed wired type that is not HV, with
AUTOIBUS = 1 and the input limit above 300 mA, when 4.9 charges and
CHG_INT_OK.AICL_OK is clear, or when the input sags (Sol R1-S5: 4.9's worker
does not need a valid input). Each run, under the lock: INT_OK, DETAILS_00,
CNFG_00, CNFG_09 and BC_STATUS re-read; a wired input that is valid or sags
with VBUS present, owned by the charger, no overvoltage, no wireless input,
CNFG_00 the probe value, CNFG_09 still the verified value (else the fallback);
fix round 3 (Sol R3-S8): CNFG_02/03/04 read in every run and compared on the
bits chg-49 owns, as in the poll (a change behind the driver falls back in that
run, not only at the next poll);
AICL still active or the input still sagging; then the input limit 100 mA
lower (not below 300 mA) through `mx_chg49_set()`, the result kept as 4.9's
aicl_current and max_charge_power = 5 V * aicl. It re-queues while that holds
and the limit is above 300 mA. 4.9 reacts to the AICL interrupt; here the state
is seen at the next 10 s poll, then the steps run at 4.9's 100 ms. A source
that collapses is lowered within that first poll's steps (chg49-test S5: a
900 mA source collapsing either way is below 900 mA by the 3rd poll and
charges again).

### 2.6 Unbind and shutdown

`mx_chg49_unbind()` (from `mx_cancel()`, after the G-CHG-RESTART unbind rule):
input limit and charging current down to the conservative values (never up),
topoff and CV as they are (a swelling 4150 mV stays); read back, failures
logged. Fix round 2: as the fallback, from whatever the field holds (a value
changed behind the driver included; the bits outside the field must still be
the probe values, CNFG_02 OTG_ILIM excepted), the read and write tried up to 3
times while the read is what failed, CNFG_09 not while the USB-C firmware owns
it (AUTOIBUS clear in the last sample, as the poll). After a chg-49 safety stop
(recovering or latched) nothing is written and CHG stays cleared.
SBoot programs the charger at the next boot. The AICL work is cancelled
synchronously after the monitor.

G-CHG-RESTART's owed CHG-on at unbind/shutdown (`mx_chg_restart_unbind()`,
before the above; fix round 6, Sol R6-S1, as 4.9): it runs only when the last
poll's kick check let 4.9 charge (`chg_on_ok`; the owed CHG-on as at a poll),
never after a chg-49 safety stop or with a permanent kick fault (`kick_dead`,
also one that came after the last poll). Otherwise CHG stays cleared, as 4.9
leaves it: 4.9 clears CHG at remove and at shutdown. There is no exception for
an input that reads absent (round 5 had one: CHGIN_OK/WCIN_OK clear,
CHGIN/WCIN_DTLS 00, no VBUSDET, read under the lock): DETAILS_00 00 is below
UVLO, not disconnected; a depleted wireless receiver or a wired source can
recover right after the reads, power can come after the unbind while the
battery is still hot, the shared lock keeps out software writers but not
source transitions, and nothing supervises charging once the driver is gone.
4.9's whole shutdown value (CNFG_00 0x04: CHG off whatever the state, and the
mode bits) is G-CHG-MODE parity, which stays closed: when nothing is owed,
CNFG_00 is left as it is (section 3).

### 2.7 integration-15: the shared CHG_CNFG lock, field ownership and the merge

integration-15 (a41ef37b3, cb2223a94) puts every CNFG_00 read-modify-write
under one leaf lock, `exynos9810_max77705_chg_cnfg00_lock()/unlock()` in the
MUIC driver: the USB-C boost (G-OTG) and G-CHG-RESTART's CHG off/on. The lock
API itself is ported into chg-49 byte for byte from a41ef37b3 (13225f43c: the
header declarations and stubs, the mutex and the two exported functions;
nothing else of that commit).

Fix round 2 (Sol R2-S7, the owner's decision, int15 told the same): the same
lock (same API names) covers every shared CHG_CNFG read-modify-write, CNFG_00
and CNFG_02; the comments in the header and the MUIC driver say so, in
integration-15's own wording. The boost programs CNFG_02 OTG_ILIM before it
turns on and restores it after it turned off, so a chg-49 poll can run with
OTG_ILIM changed while CNFG_00 is still the probe value; before round 2 that
read as foreign bits and stopped charging for the boot. Field ownership:

| register | chg-49 | the USB-C boost (G-OTG) | the rest |
|---|---|---|---|
| CNFG_00 0xB7 | bit 0 CHG: the safety stop's CHG-off and the recovery's one CHG-on (G-CHG-RESTART's writer) | OTG|BOOST (bits 3, 1) | probe values (G-CHG-MODE closed): compared, never written |
| CNFG_02 0xB9 | CHG_CC (bits 5:0) | OTG_ILIM (bits 7:6) | - |

chg-49 never compares, latches on or writes a field it does not own; every
CNFG_02 write (the step, AICL never, the fallback, the recovery, the unbind)
and every chg-49 CNFG_00 write holds the lock from the read through the
read-back and writes the byte just read with only its own field changed
(lock order: the driver lock, then the leaf lock). The kick check and the
self-test compare CNFG_02 on bits 5:0 once a chg-49 gate is armed (closed:
the whole byte, as int14). chg49-test runs the boost as a second writer
(setup, on, off, restore; between runs, preempting right after one of the
driver's reads, or holding the lock mid-RMW across a run), including both
transition windows.

Merging chg-49 onto integration-15: see section 2.9 (round 2).

The later chg49-hv work (AFC, QC 2.0, PD) attaches to int15's USB-C
command-result consumer hook, `exynos9810_max77705_usbc_register()`
(d914656cf; ownership table in integration-15.md section 2.5): it never reads
the MCU latches or the command window itself.

### 2.8 The bounded recovery (fix round 2)

A failure that was only an I2C transfer error (a read, a write or a read-back
transfer that failed; nothing read that was wrong) with G-CHG-RESTART open
starts an episode instead of the latch:
- charging stays off: the safety stop's CHG-off (read back; tried again at
  every poll after a transfer error);
- attempts only from the kick check of a poll whose sample is fresh and valid,
  after the 4.9 policy and the kick's battery/input checks passed (4.9 would
  charge), with an input and the boost off; a poll without them waits and
  uses no attempt; never a kick in that poll;
- at most 3 attempts per episode, the first 10 s after the failure, then
  20 s and 30 s later (~60 s); at most 8 recoveries per boot;
- one attempt: the CHG-off must have been read back; every managed register
  read fresh: the bits chg-49 owns must be the probe value outside the armed
  fields, and in an armed field this driver's expected value or its last
  write that was not read back; the input limit and charging current down to
  at most min(the conservative values, the last 4.9 target), the CV to at most
  4.9's present float voltage, each read back; all four read again and
  compared; then (fix round 3, Sol R3-S9) the kick check's register checks and
  4.9 limits on exactly those values and CNFG_00 as the CHG-on leaves it
  (`mx_kick_regs()`, shared with the kick check): every limit, also one whose
  write gate is closed (the swelling top-up's 4150 mV with G-CHG-CV closed,
  the swelling or cold-tier CC and the mix input with G-CHG-CURRENT closed,
  CC <= 1500 mA after the fallback); if one fails, CHG stays off and the
  attempt is not used (again at the next poll); then one CHG-on (probe value
  with CHG cleared to the probe value, under the shared lock) with INT_OK and
  DETAILS_00 read again under the lock right before the write: no valid
  input any more (an unplug after the sample) keeps CHG off, no attempt used;
  read back;
- a transfer error ends the attempt (the CHG-off is made sure again); a value
  that cannot be explained (in a field chg-49 owns, or outside them), a
  read-back that is not the byte written, or the attempts used up latch: no
  kick and no CHG-on for the rest of the boot;
- after a recovery only decreases for the rest of the boot (`c49_dead`), the
  target recomputed at the next poll, the kick from the next poll on (4.9's
  restart handles a watchdog that expired meanwhile);
- the wakeup source is held while an episode waits on an input outside a 4.9
  stop that does not end by itself (a kick limit the attempt waits on counts as
  such a stop).

Log lines: `chg-49: no safe charger state could be verified (...): ...; a
transfer error only: verified recovery in 10 s (at most 3 attempts in ~60 s,
charging off meanwhile)`, `chg-49: recovery attempt n of 3 failed (...): the
next in N s, charging off meanwhile`, `chg-49: recovered after a transfer
error (attempt n of 3, recovery m of 8 this boot): every managed register
verified, ...`, or the latch: `... no kick and no CHG-on for the rest of the
boot`.

### 2.8a CNFG_00 with the boost on at probe (fix round 3, Sol R3-S10)

A boot with a USB-C device attached (or a boost left on by the boot firmware
or a previous kernel) has OTG|BOOST in CNFG_00 at probe. That value is no
reference for charging, and round 2 kept it as one: chg-49 stayed hands-off
and int14's kick check refused CNFG_00 after the boost-off, for the whole
boot. Now (`mx_c00_ref_init()`, `mx_c00_ref_check()`):
- at probe the reference becomes the probe value without OTG|BOOST, pending;
  the log says so;
- while it is pending CNFG_00 is accepted nowhere (`mx_cnfg00_ok()`): no kick,
  no chg-49 write, no G-CHG-RESTART write, no AICL step;
- it is verified when a fresh valid sample has the boost bits off and CNFG_00
  exactly the reference on two samples in a row, the reference a charger mode
  (BUCK and WDTEN set); anything else keeps it pending (fail closed, logged
  once);
- a reference with CHG cleared (the boost ran without the charger) gets CHG,
  as an owed CHG-on of G-CHG-RESTART (4.9 sets charging again after the OTG
  detach): set at the first poll in which 4.9 would charge, as after an
  unplug (with G-CHG-RESTART closed it stays as it was);
- field ownership and the gates stay as in 2.7: the boost's bits are never
  compared or written by this driver, every write keeps its gate.
The kick and chg-49 then run from the verified reference; the 9 V sample
count runs on every sample, also while writes are held, so a 9 V input is
known once they resume.

### 2.9 Merging with integration-15

Merging chg-49 onto integration-15 9d67c92bb (round 6; `git merge-tree`, and a
real merge in a temporary worktree). chg-49 uses integration-15's own
`CNFG00_OTG_BOOST` line and name (c80327bc2). Textual conflicts and their
resolution:

- `include/linux/soc/samsung/exynos9810-max77705-muic.h` (as in rounds 1 to 5):
  take integration-15's header (a superset of chg-49's).
- `max77705-ro-battery.c`, two hunks. The `struct mx_ro` fields: chg-49's
  (int15's `restart_restore` dropped). `mx_chg_restart_unbind()`: chg-49's
  (2.6). int15 s6 (f8475cc47) re-reads INT_OK and DETAILS_00 under the lock
  right before G-CHG-RESTART's CHG-on in `mx_chg_restart_on()` and exempted
  the unbind restoration from it (`restart_restore`, set around the unbind's
  owed CHG-on). chg-49's unbind sets no such flag, so the merge also removes
  the flag's bypass (Sol R6): the re-check, un-indented, applies to every
  CHG-on, the unbind's authorized one included, and its comment says so.
  `mx_chg_restart_on()` has no textual conflict otherwise.
- `tools/testing/crownlte/kick49-mutants.sh`: chg-49's three unbind mutants
  (the new code) plus int15's lock mutants.
- Without a textual conflict, edited by the resolution: `kick49-test.py`
  (merges by itself since chg-49's harness no longer touches the input stubs;
  the stub struct's dead `restart_restore` goes), `integration-15.md` (its
  sentence about the restoration flag), and int15's
  `bat-chg-on-unplug-test.py`, which cuts `mx_chg_restart_unbind()` into its
  own harness: its struct gains `c49_unsafe` and loses `restart_restore`, its
  case E (unplugged at the last poll) expects CHG left cleared, and new cases
  cover a sagging source, a charger attached since the last poll, an
  authorized last poll (CHG set; the input gone at the re-check or pulled
  between the CNFG_00 read and the re-check: left cleared, no write), a
  CHG-on owed over an unplug and authorized at the attach poll, a kick fault
  and a chg-49 safety stop after an authorized poll. Its mutants: the re-check
  removed, the WCIN branch dropped, and the unbind rule's (without the policy,
  when unplugged, never, a kick fault or a safety stop ignored); the two on the
  flag go with it.

The resolution tool is `resolve7.py` (per hunk, then the edits above) on the
build host. The merged tree: max77705-ro-battery.o and exynos9810-max77705-muic.o
build with W=1 and no warning; one `CNFG00_OTG_BOOST` define; five lock sites;
no `restart_restore` left in the code; bat-chg-on-unplug-test (adapted) PASS,
its mutants 7 of 7 caught; kick49-test PASS (1,650,000 polls, 0 mismatches); bat-otg-closed-test PASS;
chg49-test PASS (73 named scenarios, 1500 random sequences, 0 violations; every CNFG_00 write required to hold the lock); kick49-mutants 54 of 54; chg49-mutants 84 of 84.
The branch contains no integration-15 commit (only the byte-identical port of
its lock API, 13225f43c from a41ef37b3); it is based on integration-14
f7647c1e7.

### 2.10 What stays as before

The 4.9 temperature policy, the safety timer, the CISD overvoltage latch, the
watchdog kick and its CNFG_06 rules, G-CHG-RESTART and the wakeup-source rules
are unchanged; chg-49 adds two inputs to the shared 4.9 state (siop_level and
the float-voltage state) and the hooks above. With both gates closed the
driver writes nothing new and the kick decision is int14's (checked by
chg49-test with the gates closed and by kick49-test). After a permanent kick
fault (`kick_dead`: CNFG_06 changed or CHGPROT locked) the kick check no longer
runs, so chg-49 writes nothing either; the watchdog ends charging as before.

## 3. Differences from 4.9 that remain

| 4.9 | 6.12 chg-49 | why |
|---|---|---|
| AFC / QC 2.0 9 V, USB PD PDO selection | not negotiated; the input stays 5 V; PD contracts get the conservative values | needs the USB-C MCU opcode path with its result interrupt (APCmdResI) and the PD power-ready event; the MCU interrupt is owner gate G-USBC-IRQ, being opened in int15. Doing it by polling AP_DATAIN now would race the int15 interrupt handler for the same latches. Next step: chg49-hv on int15 (section 6) |
| PD 5 V: input = PDO 1's current (often 3 A), charge up to 2850 mA | conservative values (425/500 mA at most) | PDO list not read (same reason) |
| AFC detach workaround (TKEY unlock, debug-address writes) | not done | hidden PMIC registers through the 0x66 owner; only relevant after an HV check, which never happens here |
| unplug: 475 / 550 mA | the conservative values (425 / 500 mA at most) | below every 4.9 cap; the attach programs the cable's values at the first poll |
| 1st full at topoff 400 mA, then 2nd stage at 200 mA | topoff 200 mA from the start | the 2nd full ends the charge in both; the 1st-full FULL status earlier and the CHG toggle are not reproduced |
| init writes: CNFG_01 (fast-charge timer, restart threshold, pre-qual off), TO_TIME 30 min, VCHGIN_REG 4.5 V, VBYPSET, FSW 1.5 MHz, skip mode, CHG_EN | SBoot's values stand | not current or CV parity; each is a separate charger behaviour change; listed for a later decision |
| AUTOIBUS-off opcode when the USB-C firmware owns the input limit | CNFG_09 not written then (followed, logged once) | an MCU opcode write |
| USB SuperSpeed 900 mA (gadget notify) | 475 mA on an SDP | no notify from the 6.12 gadget to this driver |
| AICL by interrupt | seen at the next 10 s poll, then 100 ms steps | no charger interrupt in this driver |
| charger remove/shutdown: CNFG_00 = 0x04 (CHG off whatever the state, the mode bits), CNFG_09 = 0x0F | input/charging current down to the conservative values; CNFG_00 CHG left cleared when G-CHG-RESTART owes it and the last poll did not let 4.9 charge (fix round 6), otherwise CNFG_00 untouched | the whole CNFG_00 value is G-CHG-MODE parity (closed); SBoot programs the charger at the next boot |
| store / slate mode | none | G-CHG-MODE closed |
| age forecast CV steps | none | inert on Lineage (batt_cycle = -1), see 1.5 |
| charging CPU frequency cap (owner patch, `charger,charging_cpu_max_freq`) | none | not a charger register; separate item |

## 4. Self-test (trial DTBs: `samsung,selftest-ms` on the battery node)

Two extra lines after the kick line:

```
battery selftest: chg-49: G-CHG-CURRENT armed (9 V sub-switch closed, no HV negotiation in this build), G-CHG-CV armed; cable USB (SDP) (bc 81 cc0 11 pd1 00 vbyp 4887 mV autoibus 1); target in 475 mA cc 550 mA topoff 200 mA cv 4350 mV
battery selftest: chg-49: read back CNFG_09 12 (475 mA) CNFG_02 0b (550 mA) CNFG_03 01 (200 mA) CNFG_04 13 (4350 mV); 4.9 state health 0 status 0 swelling 0 block 0 events 00 cv_drop 0 mix 0 chg_limit 0 siop 100 aicl 0 mA max_power 2375 mW; writes 3 fails 0 aicl_steps 0 -> PASS
```

Every poll that changes a chg-49 register also logs one line (at most 64 per
boot), so a run on a wall charger, without the serial link, leaves its record in
the console tail (pmsg):

```
max77705-ro-battery ...-0036: chg-49: cable TA: now CNFG_09 47 (1800 mA) CNFG_02 2a (2100 mA) CNFG_03 01 (200 mA) CNFG_04 13 (4350 mV)
max77705-ro-battery ...-0036: chg-49: cable none: now CNFG_09 10 (425 mA) CNFG_02 09 (450 mA) CNFG_03 02 (250 mA) CNFG_04 13 (4350 mV) (unplugged: conservative values)
max77705-ro-battery ...-0036: chg-49: cable TA: now CNFG_09 47 (1800 mA) CNFG_02 1c (1400 mA) CNFG_03 01 (200 mA) CNFG_04 13 (4350 mV) (4.9 charging off: decreases only)
```
(The probe values shown are the int14 SDP trial's; the real ones are in the
probe line.) Other suffixes: `(USB-C status unreadable: conservative values)`,
`(input sagging: decreases only)`, `(the USB-C boost is on: decreases only)`,
`(after a fallback: decreases only)`. Failure lines: `chg-49: register .. :
...: down to safe values ...`, `chg-49: no safe charger state could be
verified (...): charging ended now (CNFG_00 CHG cleared through
G-CHG-RESTART) ...`, and the recovery lines of 2.8.

PASS: no fallback, and while kicking every armed field holds what the last poll
applied (the conservative values for PD, wireless, 9 V without the sub-switch,
an unreadable status). The second line also reports `recoveries N` and ends
`FELL BACK (decreases only)` after a fallback (also after a recovery), `NO
SAFE STATE (recovering, no kick, CHG cleared)` during an episode, or `NO SAFE
STATE (no kick, CHG cleared)` after the latch. The selftest's
`chg_cnfg_changed` compares CNFG_02/03/04/09 with the expected values, so the
existing PASS/FAIL line stays meaningful. At probe:
`chg-49: G-CHG-CURRENT ARMED (...), G-CHG-CV ARMED; probe CNFG_09 13 (500 mA) ...`.

## 5. Tests

- `tools/testing/crownlte/chg49-test.py` (fix rounds 1 to 3): compiles, cut
  out of the driver, its own structs, `mx_read()`/`mx_read_u8()`/
  `mx_fg_word()`, the three real writers (kick, G-CHG-RESTART, chg-49), the
  real sample (`mx_update()` -> `mx_sample()`: the fuel gauge words, the
  thermistor ADC path, the classification and the health chain; round 2,
  Sol R2-S6) and the whole poll path from `mx_kick_supervise()` down (the 4.9
  policy step, chg-49 and its recovery, the kick, G-CHG-RESTART, the wakeup
  source), `mx_aicl_work()`, `mx_chg49_arm()` and the unbind paths, over a
  stub SMBus charger and fuel gauge: a watchdog (80 s without a kick: CHG_DTLS
  0x0B until CHG is set again), weak sources (AICL, or a collapse to
  undervoltage with or without CHGIN_OK), per-read failures and read/write
  failure bursts, write / read-back / fallback / CHG-off failures (also inside
  the AICL worker), an unreadable USB-C status, registers changed behind the
  driver (also right after one of its reads), battery absent and dead,
  varied probe values (input up to 3200 mA, CC up to 3150 mA, topoff up to
  500 mA, CV 4300/4350/4360 mV). The USB-C boost is a second writer of CNFG_00
  OTG|BOOST and CNFG_02 OTG_ILIM, each step an RMW under the shared lock:
  between runs, preempting right after one of the driver's reads (blocked
  until its unlock while it holds the lock), or holding the lock mid-RMW across
  a run (Sol R2-S7). Event order (Sol R2-S6): every AICL work item due at or
  before an event's time runs first in the old world (an item due at the
  event's own ms runs first); `queue_delayed_work()` keeps a pending item's
  deadline. Invariants after every poll, every AICL worker run (Sol R2-S8)
  and the unbind: writer confinement (CNFG_00 only bit 0, CNFG_06 only WDTCLR,
  the four fields, CV 4350/4150 only, never OTG_ILIM; CNFG_02 and chg-49's
  CNFG_00 writes under the lock; no update lost against the boost); input and
  charging current never above 4.9's cap for the cable actually attached and
  the 4.9 policy; CV <= 4150 mV whenever 4.9's float voltage is 4150; no rise
  while 4.9 is off, the checks fail, the status is unreadable, the input sags,
  the boost is on, after a fallback or during a recovery; the worker only
  lowers, never below 4.9's 300 mA floor, and runs AICL on 5 V wired types
  only; a kick only in a verified state (also: every bit outside the chg-49
  fields the probe value); the safety stop clears CHG in the same run, CHG
  stays cleared while a recovery waits, no kick while unsafe, in the
  recovering poll or after the latch, a recovery ends with CHG set, at most
  the conservative values and 4.9's CV; after a fallback at most the
  conservative values; a failed write never ignored, a failed fallback write
  always the safety stop; no fallback or safety stop without a fault source
  (the boost and its transition windows included); the driver's 4.9 float
  voltage state equals the model's; unbind at most the conservative values.
  Fix round 3 (Sol R3-S8/S9): the worker's invariants after every run without
  exceptions for events in between: the caps and the swelling CV of the last
  sampled poll (the policy the driver acted on; the worker never raises and
  verifies every managed register), AICL steps only on the 5 V wired type of
  that poll with a CHGIN input at the work's time. The only exemption (fix
  round 4, Sol R4-S12): a register those limits read (CNFG_02, CNFG_04,
  CNFG_09) was changed behind the driver since that poll and this run could
  not verify it: CNFG_02/04 not read successfully in the run (the worker
  compares each one right after its read), CNFG_09 not read or not acted on (the
  worker compares it only after its input checks; it counts as verified when
  the run stepped it or fell back). Fix round 5 (Sol R5-S2): each limit only for
  its own register (the input cap for CNFG_09, the charging-current cap for
  CNFG_02, the swelling CV for CNFG_04); the other limits stay checked. Every CNFG_00 CHG-on write (fix round 4, Sol
  R4-S11: each write, not the net change of a poll, so the second half of
  G-CHG-RESTART's off/on restart counts too), on the registers at that write,
  authorized whatever write gate is open: 4.9 charging, the kick's battery
  checks, and every limit of the kick check (the 4.9 model's swelling CV and
  CC, cold tier, mix and wireless limits; CV <= 4350 mV, CC <= 1500/2850 mA,
  input <= 3000 mA while G-CHG-CURRENT is live); the recovery's also with an
  input at the write. Unbind's CHG-on (G-CHG-RESTART's owed one) has its own
  rule, asserted separately (fix rounds 5 and 6, Sol R5-S1/S3, R6-S1/S2): only
  when the last poll's kick check let 4.9 charge (the model's authorization on
  that poll's registers, CNFG_00 accepted), never after a chg-49 safety stop or
  with a permanent kick fault, both as the driver holds them at the unbind
  itself (the U record reports `kick_dead`: a fault after the last poll
  counts), no exception for an absent input. INJ_ONFAIL fails a poll's next
  CNFG_00 CHG-on write, which leaves G-CHG-RESTART's CHG-on owed after an
  authorized poll. Actors: an unplug right after the sample's last
  read (between the sample and the CHG-on), a boost on at probe (CNFG_00 1f or
  1e), and (rounds 5 and 6) a permanent kick fault, also in the random walks,
  some between the last poll and the unbind. The
  HV sample count reads the 9 V the sample saw (round 5: at an unplug right
  after the sample it had read the unplugged world; seeds 59 and 71 found it
  with an HV source pulled and attached again between two samples). On clean sequences also 4.9 parity (registers,
  kick, safety timer). 73 named scenarios, including every Sol R1 to R6
  reproduction (S9 with G-CHG-CV closed, its variants for every closed-gate
  limit, the unplug before the CHG-on; S10 with a boost-on probe value, with
  CHG off, and with a CNFG_00 that is not the reference after the boost; R5:
  unbind with a sagging DCP at 51.0 C, with a charger attached after the last
  unplugged sample, with a kick fault; the HV source pulled and back, or
  replaced by a DCP; R6: unbind unplugged at the last poll (left cleared; fails
  on the round-5 driver), a kick fault between the last poll and the unbind,
  unplugged and after an authorized poll whose restart CHG-on failed, and that
  authorized case without the fault: CHG set), 4.9's mix limit on a 5 V
  source (parity; round 6: the mix-formula mutant had been caught only by the
  random walks), and 1500 random sequences (422 clean, 374 with the boost): 200,279 polls, 3,270 AICL worker runs, 62,191 kicks, 25,773 chg-49 writes, 477 fallbacks, 257 without a safe state (61 recovered, 162 latched), 0 violations. 100 further seeds (20 to
  119): 100 of 100 PASS. On the round-4 driver (2329a8050) both R5-S1 unbind scenarios
  fail. On the round-2 driver (5e5693cd6) every S9 scenario, the
  worker-verification scenario and both S10 resume scenarios fail.
  On the fix-round-1 driver (058570930) the new harness fails every S7
  scenario (with the CNFG_02 lock requirement off as well: the boost windows,
  the interleavings, the CHG-off during the boost), every recovery scenario and
  the unbind scenario; the S6 and S8 scenarios check the harness itself and
  pass there.
- `kick49-test.py`: its harness gained `c49_latched` and `c00_pending`, and its
  4.9 model an optional sampled `chg_on` for the input-undervoltage rule
  (default as before); round 6: the unbind oracle allows a CHG-on only where
  4.9 charges (no exception for an absent input; its round-5 input stubs are
  gone again), the unplugged unbind case is left cleared, a sagging-source
  case too, and KICK_LATE puts a kick fault after an authorized poll whose
  CHG-on failed, right before its unbind (left cleared); PASS (1,650,000 polls, 0 mismatches);
  `kick49-mutants.sh` 52 of 52.
- `chg49-mutants.sh`: 84 mutations, 84 caught (the round-0 and round-1 set on the new
  code, plus round 2: the worker ignoring its failed write, the fallback
  without the safety stop, CNFG_02 compared as a whole byte or OTG_ILIM owned,
  an unlocked CNFG_02 write, a CNFG_02 write from the cached value, a CHG-off
  that is not field only, hands-off or raises while the boost is on, the
  conservative topoff at the probe value, transport and semantic failures
  swapped, a recovery without verification, accepting a foreign field, without
  lowering, without its bound or the CHG-off retry, a kick in the recovery poll,
  an unlocked CHG-on, the unbind from the cached value; round 3: the recovery
  without the kick-limit check or with the limits of open gates only, the
  CHG-on without the input re-read, the worker without the register
  verification, no pending reference at probe, the pending reference
  accepted, never verified or verified on one sample, a reference without CHG
  given no owed CHG-on; round 4: unbind's CHG-on unconditional, or without the
  unplugged case; round 5: the kick-fault guard removed; round 6: the
  unbind's CHG-on unconditional, when unplugged, or never; the round-5
  absent-check mutants went with the code).
  The recovery's unlocked-CHG-on mutant has a longer anchor since round 5
  (its old one also matched `mx_chg_on_absent()` and was not applied).
- The int14 host-test suite on this tree: every entry rc 0.

## 6. Trial packs and run sheet

Pack `chg49-5v` = the int14 r6 trial pack with the chg-49 kernel and the
`romram-v23a-int14-chg49-5v` DTB (G-CHG-CURRENT 5 V + G-CHG-CV armed,
G-CHG-RESTART open, PMIC RTC off), ROM-in-RAM, ramdisk build-41. No `chg49-hv`
pack: with no HV negotiation nothing can put 9 V on the input, so a pack would
test nothing beyond chg49-5v (the `-chg49-hv` DTB is built and checked for
composition only).

### Unattended (PC USB port, SDP; a CDP port if the PC has one)

As the int14 r6 unattended run (RECOVERY trial, serial on COM4, PID1 restart at
~120 s, restore RECOVERY 8763860c). Pass criteria from the console/pmsg tail:
1. `chg-49: G-CHG-CURRENT ARMED ... G-CHG-CV ARMED; probe CNFG_09 ...` at probe;
2. the kick line `charger wdt kick: started (... cv 4350mV cc 550mA ...)`
   (SDP: cc 550 mA; the input limit 475 mA shows in the selftest);
3. both `battery selftest: chg-49:` lines, the second ending `-> PASS`, with
   `CNFG_09 12 (475 mA) CNFG_02 0b (550 mA) CNFG_03 01 (200 mA) CNFG_04 13`
   on an SDP (CDP: `3b (1500 mA)`, `1e (1500 mA)`); `fails 0`;
4. the main selftest line `-> PASS`, `chg_cnfg_changed=0`;
5. no `chg-49: register ...` error, no `fallback failed`, no `G-CHG-RESTART ... failed`;
6. `battery` status Charging, current_now positive (Lineage battery or
   `dumpsys battery`), as int14.
On an SDP the change against int14 is small (500 -> 475 mA input, 450 -> 550 mA
charge); its value is that every write path, read-back and the selftest run on
hardware before a charger with higher currents is used.

### Attended (the owner's fast charger, wall)

Same pack, the owner present, phone on the wall charger (not the PC); the
serial log is not available on a wall charger, so read the result after the
trial from pmsg (first-return-pmsg.bin) as for the sleep trials, or run the
trial on the PC first and then move the cable to the charger after the kick
started and the selftest passed (the replug is a new attach: watch the
`charger wdt kick` lines and the chg-49 type in the next selftest only if the
log is still flowing).
Watch for:
1. the cable type in the selftest line: a Samsung 15 W AFC adapter is a DCP:
   `cable TA` with `CNFG_09 47 (1800 mA) CNFG_02 2a (2100 mA)`; with a USB-C
   cable from a non-PD 3 A source: `(4.9 Rp level applied)` and `77 (3000 mA)`,
   `39 (2850 mA)`; a PD charger: `cable PD (PDO list not read: conservative values)`
   and at most 425/500 mA (no HV, no PD current in this build);
2. charging current (current_now) around 1.5-2 A on a DCP below ~80 % (it
   tapers in CV);
3. temperatures: battery (batt_temp) should stay below 41.0 C on a desk; if it
   reaches 41.0 C the swelling stop is expected (kick stops, CC 1400 mA cap);
   a USB connector NTC (usb_temp) rising fast or above 60 C: unplug at once;
4. no `chg-49` error lines, no `fallback`, `aicl_steps` small (0 on a good
   charger; a weak charger or a long cable may show a few steps down from 1800 mA);
5. unplug and replug once: the next selftest (if captured) or the log should
   show the type again and `writes` growing by a few, never `fails`.
Stop the test and unplug if the phone gets hot to the touch at the USB
connector, the charger makes noise, or the screen shows a charging error.

## 7. Open points

- HV: chg49-hv on int15 through its USB-C consumer hook
  `exynos9810_max77705_usbc_register()` (2.7), with AFC (opcode 0x21 and its
  result through the interrupt), the 500 mA pre-AFC input, QC 2.0 fallback,
  the detach workaround through the 0x66 owner, PD SRCCAP read and PDO
  selection; the 9 V current policy here is already model-tested.
- Which charger the owner uses for the attended run (AFC, PD or both) decides
  what the attended run shows.
- SBoot's settings on a DCP are not logged yet; the first DCP selftest shows
  them (probe line).
- AUTOIBUS = 0 on some input (USB-C firmware owning the limit) would leave the
  input limit to the MCU; the log says so once.
- int14's `mx_sample()` updates the temperature-health hysteresis only when the
  charger reports no DEAD battery, no input over- or undervoltage: during such a
  report the hysteresis stands still (conservative; int14 code, unchanged here;
  the chg49-test model follows it).
- G-CHG-RESTART's owed CHG-on (`mx_chg_restart_on()`, int14 code; int15 has
  its own locked version) has the same sample-to-write window as the recovery
  had: an unplug after the sample leaves CHG set with no input (it charges
  nothing; 4.9 sets CHG at the attach anyway). chg49-test reaches it with its
  unplug actor. integration-15 s6 (f8475cc47) adds the re-read of
  INT_OK/DETAILS_00 under the lock right before that write; on the merged tree
  it covers every CHG-on, the unbind's authorized one included (2.9).
- A CNFG_00 that is not the reference after a boost-on probe (2.8a: BUCK or
  WDTEN off, a mode bit changed) keeps the boot without charging (fail closed,
  logged once); only a matching value resumes it.
