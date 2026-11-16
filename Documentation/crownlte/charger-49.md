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

`mx_chg49_set()`: read the register; it must equal the value this driver
expects there (the probe value, or its own last verified write), else
"register changed outside this driver"; write the field (other bits as read);
read back; the read-back must equal the value written. The sample takes only
verified read-backs (Sol R1-S1).

Before anything is applied, every register chg-49 manages, armed or not
(CNFG_02/03/04, and CNFG_09 while the charger owns it), must hold what the
driver expects (`mx_chg49_verify()`, Sol R1-S1). A mismatch, or any write or
read-back failure, calls `mx_chg49_fail()` (Sol R1-S2):
- every armed input limit and charging current down (never up) to at most
  min(the conservative values, the current 4.9 target for this cable and
  state); the CV down to at most 4.9's present float voltage (a swelling
  4150 mV is kept); the topoff as it is; each write read back;
- the bits outside the fields, and every field of a closed gate, must still be
  the probe values;
- from then on chg-49 only lowers (`c49_dead`): every later target is capped
  at the conservative values and no field rises, also not at an unplug; the
  kick runs on int14's checks (CC <= 1500 mA);
- if any of that cannot be verified (a read fails, a write fails, a foreign bit
  or a changed closed field), `mx_chg49_unsafe()`: no kick for the rest of the
  boot and, with G-CHG-RESTART open (int14 r4 on), CNFG_00 CHG cleared at once
  through G-CHG-RESTART's CHG-off write, read back: charging ends in that poll.
  That read-modify-write holds the shared CNFG_00 lock of integration-15
  (`exynos9810_max77705_chg_cnfg00_lock()`, section 2.7) from the read to the
  read-back, so it cannot drop the USB-C boost's OTG|BOOST bits.
  No CHG-on follows (not at unbind/shutdown either) and the wakeup source is
  released. With G-CHG-RESTART closed, or if the CHG-off write fails, the
  charger keeps its present settings until its watchdog expires (~80 s,
  inferred from the q34/q48 logs) and stays off until a reboot; the log says
  which.

The conservative values (`mx_c49_cons()`) are never above the probe values
and never above the lowest 4.9 wired caps: input 425 mA (the mix limit,
CNFG_09 0x10), charging current 500 mA (TIMEOUT); topoff the probe value. They
are below every 4.9 cap for any cable and state.

Order inside a poll: CV first (4.9 writes the swelling float voltage before it
turns charging on), then input limit, charging current, topoff (4.9 order).

### 2.3 When it writes (the policy interplay)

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
logged. After a chg-49 safety stop nothing is written and CHG stays cleared.
SBoot programs the charger at the next boot. The AICL work is cancelled
synchronously after the monitor.

### 2.7 integration-15: the CNFG_00 lock and the merge

integration-15 (a41ef37b3, cb2223a94) puts every CNFG_00 read-modify-write
under one leaf lock, `exynos9810_max77705_chg_cnfg00_lock()/unlock()` in the
MUIC driver: the USB-C boost (G-OTG) and G-CHG-RESTART's CHG off/on. chg-49
writes CNFG_00 in one place only, the safety stop's CHG-off in
`mx_chg49_unsafe()` (the gates never touch the CNFG_00 mode bits: G-CHG-MODE
closed); it takes that lock (d91642dd1). The lock API itself is ported into
chg-49 byte for byte from a41ef37b3 (13225f43c: the header declarations and
stubs, the mutex and the two exported functions; nothing else of that
commit).

Merging chg-49 onto integration-15 (checked against f9c344c04 and, with a
build and the tests, dd8a5c3d4): the driver, the MUIC driver, power-gates.md
and kick49-test.py merge automatically; one textual conflict in
`include/linux/soc/samsung/exynos9810-max77705-muic.h`, where int15's
d914656cf appended its USB-C hook declarations right after the same lock
lines. Resolution: take integration-15's header unchanged (a superset of
chg-49's). The merged tree: max77705-ro-battery.o and
exynos9810-max77705-muic.o build with W=1 and no warning; the merged driver
has three CNFG_00 lock sites (int15's two, chg-49's one) and one lock
definition; chg49-test PASS with every CNFG_00 write required to hold the
lock (the harness switches to that when G-CHG-RESTART's own path takes it);
kick49-test PASS; int15's kick49-mutants 54 of 54.

The later chg49-hv work (AFC, QC 2.0, PD) attaches to int15's USB-C
command-result consumer hook, `exynos9810_max77705_usbc_register()`
(d914656cf; ownership table in integration-15.md section 2.5): it never reads
the MCU latches or the command window itself.

### 2.8 What stays as before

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
| charger shutdown hook CNFG_00 = 0x04, CNFG_09 = 0x0F | input/charging current down to the conservative values, CNFG_00 untouched | CNFG_00 is G-CHG-MODE / G-CHG-RESTART territory |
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
`(input sagging: decreases only)`, `(after a fallback: decreases only)`. Failure
lines: `chg-49: register .. : ...: down to safe values ...`, `chg-49: no safe
charger state could be verified (...): charging ended now (CNFG_00 CHG cleared
through G-CHG-RESTART) ...`.

PASS: no fallback, and while kicking every armed field holds what the last poll
applied (the conservative values for PD, wireless, 9 V without the sub-switch,
an unreadable status). The second line ends `FELL BACK (decreases only)` or `NO
SAFE STATE (no kick, CHG cleared)` after a failure. The selftest's
`chg_cnfg_changed` compares CNFG_02/03/04/09 with the expected values, so the
existing PASS/FAIL line stays meaningful. At probe:
`chg-49: G-CHG-CURRENT ARMED (...), G-CHG-CV ARMED; probe CNFG_09 13 (500 mA) ...`.

## 5. Tests

- `tools/testing/crownlte/chg49-test.py` (fix round 1, Sol R1-S6): compiles,
  cut out of the driver, its own structs, `mx_read()`/`mx_read_u8()`, the three
  real writers (kick, G-CHG-RESTART, chg-49) and the whole poll path from
  `mx_kick_supervise()` down, `mx_aicl_work()`, `mx_chg49_arm()` and the unbind
  paths, over a stub SMBus charger: a watchdog (80 s without a kick: CHG_DTLS
  0x0B until CHG is set again), weak sources (AICL, or a collapse to
  undervoltage with or without CHGIN_OK), per-read failures, write / read-back /
  fallback failures, an unreadable USB-C status, registers changed behind the
  driver, varied probe values (input up to 3200 mA, CC up to 3150 mA, CV
  4300/4350/4360 mV); AICL work on its own 100 ms timeline interleaved with
  cable, Rp and unplug changes between the polls. Absolute invariants on every
  poll, AICL step and kick: writer confinement (CNFG_00 only bit 0, CNFG_06
  only WDTCLR, the four fields, CV 4350/4150 only); input and charging current
  never above 4.9's cap for the cable actually attached (ground truth) and
  policy; CV <= 4150 mV whenever 4.9's float voltage is 4150; no rise while 4.9
  is off, the checks fail, the status is unreadable or the input sags; a kick
  only in a verified state; after an unverifiable state no kick and CHG
  cleared in the same poll; unbind at most the conservative values. On clean
  sequences also 4.9 parity (registers, kick, safety timer) with the 4.9 model
  on the driver's 30 s full-poll clock. 19 named scenarios, including every
  Sol R1 reproduction (each fails on the pre-fix driver 66e312248), and 1500
  random sequences (728 clean), 195,655 polls, 570 fallbacks, 261 unverifiable
  states: 0 violations.
- `kick49-test.py`: its harness gained the `c49_unsafe` field; PASS
  (1,650,000 polls, 0 mismatches); `kick49-mutants.sh` 52 of 52.
- `chg49-mutants.sh`: 50 mutations (the round-0 set on the new code plus the
  fix-round ones: no verification, the old sample overwrite, the fallback's old
  probe restore and missing caps, foreign bits accepted, no CHG-off, a kick in
  the unverifiable poll, raises after a fallback, unknown status keeping the
  target or raising, Rp change ignored, sag taken as unplug, the undervoltage
  early return, AICL needing a valid input or not started on a sag, the
  unconfirmed unplug, conservative values above the tables, the safety stop
  without the int15 CNFG_00 lock): 51 of 51 caught.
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
