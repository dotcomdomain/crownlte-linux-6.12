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
| (this file) | docs | integration-15.md, power-gates.md |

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
| AOD force-touch home-key click (`sec_ts.c:1456-1471`, `sec_haptic.c:610-658`) | not called | `crownlte_max77705_haptic_homekey()` (7 ms, `force_touch_intensity`), called by the touch driver for a low-power force event; -ENODEV (no hardware) while G-HAPTIC is closed |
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
| **CNFG_00 race with the battery monitor**: the boost's OTG\|BOOST read-modify-write and the battery's G-CHG-RESTART CHG off/on run under different locks on the same I2C adapter and can drop each other's bit | a shared leaf lock `exynos9810_max77705_chg_cnfg00_lock()` held by both from the CNFG_00 read to the read-back (section 4) |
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
  the host model after every poll); the CNFG_00 lock is only taken around writes that need an open
  gate.
- **SD (integrator decision):** c69e31f57 fixed the provider probe, which would have made the
  microSD host come up for the first time in the daily (new SoC/pinctrl writes, card-detect wake,
  a card used on boot-firmware rails), untested on hardware. c6a52710a keeps int14 r6's behaviour:
  with G-SD closed the rails are not registered, the host stays deferred, no SD stack (the hw3
  read-only self-test line is still printed, plus `G-SD closed: rails not registered, no SD host`).
  With G-SD open the fixed registration runs. The owner can reverse this after the int15-sd test.
- battery: the CNFG_00 lock only (section 4); touch: one call that is a no-op without G-HAPTIC.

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

## 5. Trial self-tests (DT switch, trial DTBs only)

| Gate | Switch (node) | What it does | PASS line |
|---|---|---|---|
| G-HAPTIC | `samsung,haptic-selftest` (`haptic`) | at probe, before sysfs: an intensity-0 run through the normal run path, read back MCONFIG EN/LRA/DIVIDER, MAINCTRL1 BIASEN, PWM timer 1 (duty exactly period/2, running); the stop path: EN+LRA off, PWM stopped at period/2; init restored. No run above 0. | `int15 selftest: haptic PASS intensity0-run: EN+LRA+DIV on, BIASEN, PWM 642/1284 ticks running; stop: EN+LRA off, PWM stopped at 642/1284; init restored mconfig=0x..` |
| G-LED | `samsung,led-selftest` (`rgb`) | at probe: a blink state (blue, lowest current, a few ms), every register read back; off: LEDEN/LEDRMP/LEDBLNK read back 0; LED3BRT restored | `int15 selftest: led PASS blink: LEDEN=0x80 LED3BRT=0x01 LEDBLNK=0x41; off: LEDEN=0x00 ...` |
| G-SD | `samsung,sd-rail-selftest` (`/sd-rails`) | in the provider probe, before the rails are registered (no card can be disturbed): every non-4.9 vsel on both rails, modes 01/10 and full-register writes must be refused with no PMIC write (registers read before/after); the exact request for each rail's state accepted with read-back (gate open) or refused (closed); read-only `rail_regs` sysfs | `int15 selftest: sd-rail PASS gate G-SD OPEN: refused 134/134 with no write ..., accepted 3/3 with read-back, ...` |
| G-OTG + G-USBC-IRQ | `samsung,otg-selftest` (`muic@25`) | from the first USB-C poll, waits at most 10 s for the 0x66 owner: never turns the boost on, writes nothing; reads CNFG_00 (OTG\|BOOST clear), CNFG_02/08/12, runs the off/restore path (0 writes when off), reads back every mask G-USBC-IRQ wrote, the water state | `int15 selftest: otg PASS boost off (CNFG_00=xx), ... (0 writes), G-OTG OPEN, G-USBC-IRQ OPEN CC_INT_M=xx PD_INT_M=xx INTSRC_MASK=xx (saved ...), port dry, hw4 writes N` |

A FAIL leaves that function unregistered (haptic/LED: LED off first) and prints
`... FAIL step=<x> reg=.. want=.. got=..` (+ detail lines); a switch with its gate closed prints
`SKIP`; no switch, nothing new.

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

## 8. Packs

- Kernel: KO `/mnt/ssd/int15-tools/ko`, Image `fcc327c7...` (d914656cf), config de8e1bb6, the
  five trial DTBs of section 6.
- Inputs: ramdisk **build-41** `9c899d792103106853ad0ca181560c7e8755d4a0e4ca6ce88ca63a4574b27ad5`
  (`romram-adb-audio-pid1` 04d7074, 600 s), shim `bbea9590ba9bf57c673cee723e4e6817c08cdea7`,
  parent `a8198be0`, restore RECOVERY `8763860c`. Each recovery.img is 68149248 bytes.

| Pack | recovery.img sha256 | manifest.json sha256 | loader |
|---|---|---|---|
| `rom-ram/pack-romram-int15-gates` | `d1f10bb7bb5e33cc6ca66dda67a0498d95d048943855546709e79976b5effcf7` | `3d01d3856f72361db4aca4b8f81fa625c28bbfeb99c2e4d47d4afb81e510e4e5` | `8cd0b283...` |
| `rom-ram/pack-romram-int15-haptic` | `5323fcc3784890ebc64aeb701fcbdf7fdfce5f50c6dca219816b204131775191` | `c0bafd6f6c0f535d4e5478e9f19bd208e23f8a087488e757d5ea42c9346de532` | `90202701...` |
| `rom-ram/pack-romram-int15-led` | `ce60c8b3504944ebc24428395b88b981bfe8265013769fe4f426ac3794d3a4c2` | `39aff1f668cadaaee3e7a8c8ca754d1b9729a0976f1b9b48de90b8a1b549a7fc` | `97ece23d...` |
| `rom-ram/pack-romram-int15-sd` | `ceb7fc4a29eca7d6d4fc011b0acc545205242367e24efe76032234253e20cbb5` | `e568963e84516b1cc1c2ae3634794029f2f3919a5f5f9602ca0916f6f3730d9e` | `94fbbb31...` |
| `rom-ram/pack-romram-int15-otg` | `7ee0a90224bea8cf821bd7793de0eb01f051e12b658dd3fcc8799f131468c079` | `188f566cd91bd4a5b8cac189d31e8d6b9848700768e670d712ddd1ae7566c8d3` | `e573322d...` |

PC: `trial-romram-20261104\int15-gates\`, `\int15-haptic\`, `\int15-led\`, `\int15-sd\`,
`\int15-otg\`, each with `PROVENANCE.txt` and `SHA256SUMS` (sha256 verified after the copy). The
packs contain device data: do not publish. The five packs built before the hook (70d8056f6, Image
`b5d8161f...`) are kept on gekko as `pack-romram-int15-*-r0`, never copied; superseded.

## 9. Test plan

The attended checks are in the ROM-RAM RUN-SHEET section "int15" (`romram-adb-audio-pid1-sleep`
f2ad429). Order: **int15-haptic** (the intensity-0 no-drive check first: if the motor moves,
G-HAPTIC closes again), **int15-led**, **int15-sd**, **int15-otg**, then **int15-gates** only after the
four passed. Each pack: read the `int15 selftest` line first (any FAIL: stop), then the gate's
steps with read-only dumps; the abort criteria per pack are in the RUN-SHEET. A gate moves to the
daily DTB only after its pack passed and Sol approved.

## 10. Open points and owner decisions

- **SD on the daily (Q1):** held as int14 r6 (section 3). After the int15-sd pass the owner decides
  whether G-SD opens in the daily (then the host comes up with the gate).
- **L2CTRL1 at boot (SD Q2):** never read on hardware; 0x28 is inferred from 4.9. Anything else:
  `hw3 selftest: sd-rails FAIL unknown state` and every rail operation refused (by design);
  int15-sd step 1 reads it.
- **SD rate limit (SD Q3):** 60 "on" per rail per 60 s replaces hw3's 20 per 60 s shared: a change
  of a reviewed value, for Sol.
- **Home-key click (haptic Q1):** as 4.9 it drives MOTOR_EN for 7 ms with the PWM stopped (the
  static level the hw1 analysis calls full drive in one direction); the owner may prefer the
  max-duty PWM. Kept 4.9 for parity. Only reachable with the touch force key, which no current DTB
  enables.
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
