# crownlte hardware stage hw3: microSD (G-SD), OTG/PD/DP and NFC designs

Branch `crownlte-hw-3` from 54a8021ff (hw2, Sol-approved). Build only; nothing here has run on the
phone. Delivered: item 1 (microSD) complete. Items 2 (USB OTG) and 3 (NFC): design + review in
sections 2 and 3; no code merged (see "Why not merged"). r1 = Sol R1 fixes (section 6).

| # | Item | Result | Hardware writes | Gate |
|---|---|---|---|---|
| 1 | microSD | done | SoC: dw_mmc SFRs (incl. the 4.9 SMU bypass), pinctrl; PMIC: none while G-SD is closed | **G-SD** closed |
| 2 | USB OTG host, PD, DP/DeX | design + salvage review | none | G-OTG, G-PD; G-PD-FW refused |
| 3 | NFC | design | none | G-NFC-PWR; G-NFC-FW refused |

## 1. microSD

**4.9:** `dwmmc2@11500000` at the DT root, `samsung,exynos-dw-mshc` (Samsung dw_mmc-exynos with
the SMU), SPI 249, ciu `MMC_CARD` (770) / gate `GATE_MMC_CARD` (750) at 800 MHz, ciu-div 3,
SDR timing `<3 0 2 0>`, DDR `<3 0 2 1>` (div, fine drive, drive, sample), fifo 64, 4-bit,
SDR50/SDR104, card detect gpa1-5 active low with 200 ms delay, pins gpf1-0 CLK (drive 4),
gpf1-1 CMD and gpf1-2..5 DATA (drive 3), function 2, no pull. No `vmmc-supply`/`vqmmc-supply`
in the DT: the 4.9 regulator core falls back to the regulator *name* (`regulator_dev_lookup()`
-> `regulator_lookup_by_name()`), i.e. S2MPS18 **LDO31 "vmmc"** (2.8 V) and **LDO2 "vqmmc"**
(1.7-3.3 V). Vendor userspace: `fstab.samsungexynos9810`
`/devices/platform/11500000.dwmmc2/mmc_host* auto auto defaults voldmanaged=sdcard:auto`.

**Ported:**
- `drivers/mmc/host/dw_mmc-exynos.c`: compatible `samsung,exynos9810-dw-mshc-smu` = the mainline
  exynos7-SMU type (64-bit IDMAC, CLKSEL at 0xA8, same as 4.9) with the exact 4.9
  `exynos_mmc_smu_entry0_init()` bypass (no SMU device on crownlte): `MPSBEGIN0 = 0`,
  `MPSEND0 = 0xffffffff`, `MPSLUN0 = 0xff`, `MPSCTRL0 = SECURE_READ | SECURE_WRITE |
  NON_SECURE_READ | NON_SECURE_WRITE | VALID` (4.9 `DWMCI_MPSCTRL_BYPASS`). New register define
  `SDMMC_MPSLUN0` (EMMCP base + 0x208).
- Same file, 9810 variant only (r1): the 4.9 per-mode UHS timings
  (`samsung,dw-mshc-sdr50-timing` / `-sdr104-timing`, `<sample drive>`; absent -> the SDR timing,
  as 4.9) used for SDR50/SDR104 with the tuned sample substituted once tuning found one for the
  card (`uhs_tuned`, forgotten on any non-UHS timing, i.e. every card init / power cycle); the
  CLKSEL update also clears the fine drive (bits 23:22, 0 in every 4.9 crownlte timing) and the
  ultra-low-power bits 30/19 (4.9 clears them outside HS400).
- `drivers/mmc/host/dw_mmc.c` (r1): a failed vqmmc `regulator_disable()` keeps `vqmmc_enabled`
  (the reference is still held; the regulator core keeps its counts on failure), so the next
  power on takes no second reference and the next power off retries; `vqmmc_off_failed` still
  makes the next power on reset the controller.
- `exynos9810-crownlte-hw3-sd.dtsi`: the node **at the root** (the platform device and sysfs path
  `/devices/platform/11500000.dwmmc2`, which vold matches; under `soc@0` it would not), mainline
  timing cells `<sample drive>` = SDR `<0 2>`, DDR `<1 2>`, SDR50 `<2 4>`, SDR104 `<0 3>`
  (4.9 `<3 0 4 2>` / `<3 0 3 0>`), ciu-div 3, `cd-gpios` gpa1-5 active low,
  `card-detect-delay` 200, the 4.9 pins, `vmmc-supply`/`vqmmc-supply`, and **`no-1-8-v` with no
  UHS caps** (r1): 1.8 V signalling needs the vqmmc change, a PMIC write. The armed dtsi deletes
  `no-1-8-v` and adds `sd-uhs-sdr50`/`sd-uhs-sdr104` (the 4.9 caps).
- `drivers/regulator/crownlte-acpm-sd.c` (`CONFIG_REGULATOR_CROWNLTE_ACPM_SD`): the two rails as
  regulators over ACPM. State is always read from the PMIC and decoded explicitly (r1,
  `sd_decode()`): on = mode 0b11, off = 0b00, both only at the expected vsel (LDO31 0x28; LDO2
  0x28/0x00; **int15:** LDO2 was 0x3c here, corrected to 4.9's 0x28, below); anything else is -EIO for every operation, rejected before either "already as
  wanted" success. A request for the state the rail is already in succeeds without a write; any
  change goes through the ACPM transport and is refused (-EPERM, logged once per kind) while G-SD
  is closed. Self-test line (r1): `hw3 selftest: sd-rails PASS L31CTRL(0x68)=.. (vmmc on|off)
  L2CTRL1(0x4a)=.. (vqmmc on|off 2.8 V|1.8 V), gate G-SD closed (read only)` only when both
  reads succeeded and both decode; otherwise `sd-rails FAIL unavailable: ... read <err>` or
  `sd-rails FAIL unknown state ...`.
- `CONFIG_MMC`, `MMC_BLOCK`, `MMC_DW`, `MMC_DW_PLTFM`, `MMC_DW_EXYNOS` enabled
  (`crownlte-hw3.config`; MMC was off in int10/hw1/hw2).

**Gate G-SD** (DT `samsung,sd-rail-update` on the S2MPS18 node; absent in the hw3 DTBs; the armed
tree builds as `exynos9810-crownlte-romram-v23a-hw3-gates-open.dtb`, never packed). With it the
sealed ACPM policy passes exactly these requests (`acpm_mfd.h`/`acpm_mfd.c`, 4.9 `s2mps18.c`
LDO_DESC: vsel_reg = enable_reg, vsel 1.8 V + 25 mV, enable bits 7:6 = 0b11):

| Rail | Register | Allowed request | Register value |
|---|---|---|---|
| vmmc LDO31 2.8 V | L31CTRL 0x68 | mask 0xc0: on 0xc0 / off 0x00 | 0xe8 on, 0x28 off |
| vqmmc LDO2 | L2CTRL1 0x4A | mask 0xc0: on 0xc0 / off 0x00 | vsel | 0xc0, vsel |
| vqmmc LDO2 | L2CTRL1 0x4A | mask 0x3f: 2.8 V 0x28 (4.9's 3.3 V signalling) / 1.8 V 0x00 | mode | 0x28, mode | 0x00 |

Each request: the register is read first and the request refused unless vsel is the expected one
(0x28; 0x28 or 0x00) and the mode 0b00 or 0b11; the firmware read-modify-write (FUNC_UPDATE) then
the register is read back and must equal the merge, else -EIO. "On" requests: at most 60 per
60 s per rail (int15; hw3: 20 per 60 s shared by both rails, which could refuse a power-up on
resume and lose the card), then a backoff 10 s doubling to 5 min (never a per-boot end). Every change is reversed by
the opposite request. LDO2 CTRL2 (0x4B) is never written (4.9 did not either).

**Behaviour with G-SD closed:** a card works only if the boot firmware left both rails on at the
needed voltages (2.8 V / 2.8 V); otherwise the host logs the refused enable and no card appears.
**int15:** that path never ran on hardware (the provider probe failed, "vqmmc: failed to get the
current voltage: -22", in every logged boot), and with G-SD closed int15 does not register the
rails at all, so the daily keeps int14 r6's behaviour (no SD host) until the int15-sd hardware
test; see integration-15.md.
No UHS negotiation (`no-1-8-v`, no UHS caps): the host never asks a card for 1.8 V (S18R), so a
UHS card stays at 3.3 V signalling (vqmmc 2.8 V) in high speed (50 MHz) instead of being switched by CMD11 to a 1.8 V
signalling the refused vqmmc change could not follow. A card removal powers the slot off: the
refused rail disables are logged (`failed to disable vqmmc: -1`, `could not set regulator OCR`),
the references stay balanced and the rails stay on.

**int15 corrections (Documentation/crownlte/integration-15.md):** 4.9 never set vqmmc to 3.3 V:
for 3.3 V signalling the mmc core asks for 2.7..3.1 V near vmmc first (4.9 `core.c:1626-1649`),
which the S2MPS18 LDO2 table gives as vsel 0x28 (2.8 V); 0x00 (1.8 V) only for UHS. The policy now
allows 0x28/0x00 on LDO2 (not 0x3c). The provider registers its rails without `apply_uV` (the
hardware probe failure above) and only with G-SD open; the 4.9 ramp (12000 uV/us, rising only),
the 10 ms settle and the controller reset + DAT0 wait before 1.8 V, no prescan power-up, the
channel-2 host caps (CMD23 + MMC high speed, not the eMMC caps) and the card-detect wake are 4.9
parity fixes. Trial self-test switch `samsung,sd-rail-selftest` (`exynos9810-crownlte-int15-sd-selftest.dtsi`).

**Risks:** the ciu clock is the legacy VCLK `MMC_CARD`; if its rate cannot be set/read through
the legacy CAL clock, the host computes a wrong bus clock (the log shows the actual rate). The
FSYS1 domain is on (UFS). Not hardware-tested.

## 2. USB OTG host, PD, DP/DeX (design)

**4.9:** `drivers/ccic/max77705_usbc.c` + `max77705_cc.c` + `max77705_pd.c` +
`max77705_alternate.c` (USB-C MCU at 0x25, opcode mailbox), `drivers/muic/max77705-muic.c`,
`drivers/usb/notify`, dwc3 role switching via the notifier, and the charger OTG boost in
`drivers/battery_v2/max77705_charger.c` (`CONFIG_CHARGER_MAX77705_OTG_LIMIT`).

**Design (to implement in the next stage):**
- Role detection read-only (r1, corrected): two separate states, as 4.9.
  - **Data role -> dwc3.** 4.9 `max77705_datarole_irq_handler()` (`max77705_pd.c:712-786`) reads
    `REG_PD_STATUS1` (0x0D) bit 7 `BIT_PD_DataRole` (`include/linux/ccic/max77705.h:80,177`,
    0 = UFP, 1 = DFP) on the data-role interrupt and at init detect, and dispatches through
    `max77705_notify_dr_status()` (`max77705_cc.c:187`): UFP -> device (client on, host off),
    DFP -> host (client off, host on). Qualified by attachment: the event is ignored while no CC
    attach is known (4.9 `current_pr == 0xFF` -> "INVALID IRQ"; at init only with a sink CC
    state), and a CC detach forces device mode (4.9 `notify_dr_status(..., 0)` and `current_pr =
    0xFF`, `max77705_cc.c:573-575`). A PD DR_Swap changes the data role without a power-role
    change, so the role switch follows this bit, not the CC orientation/Rp-Rd state.
  - **Power role -> VBUS only.** `REG_CC_STATUS0` (0x0A) `BIT_CCStat` bits 2:0 (4.9
    `max77705_cc.c` cc_No_Connection / cc_SINK / cc_SOURCE, lines ~588-680): cc_SOURCE (partner
    presents Rd, we source) -> `current_pr = SRC` -> VBUS boost on (G-OTG); cc_SINK and
    No_Connection -> boost off. A powered dock or PD hub can make us DFP (host) while we sink
    power, so VBUS is never derived from the data role.
- dwc3: usb_role_switch from the data role above; device mode stays the default; any error,
  unknown read or detach -> device mode (adb must never regress). PHY host-mode setup as 4.9
  (`phy-exynos9810-usbdrd.c`).
- G-OTG (closed): charger 0x69 CNFG_00 0xB7 `MODE_OTG 0x02 | MODE_BOOST 0x08` (verified against
  4.9 `max77705_charger.h:134-136`), CNFG_02 0xB9 OTG_ILIM bits 7:6 = 01 (900 mA, 4.9
  `MAX77705_OTG_ILIM_900`, verified). Still to verify before code: the 4.9 `max77705_set_otg_limit()`
  dynamic limit path, CNFG_08/CNFG_12 switching-frequency/skip-mode writes and the BYP overcurrent
  handling. With G-OTG closed, host mode works only with a self-powered hub / powered Y cable.
- PD (G-PD): MCU write opcodes (role swap, PDO selection) only behind G-PD; the 4.9 boot-time MCU
  firmware update is **refused** (G-PD-FW, not ported). DP alt-mode/DeX: needs PD (alternate
  mode VDMs), the SBU switch, the DECON external path and the 4.9 displayport driver; HDCP keys
  live in the TEE. After OTG.

**Salvage review** (`gekko:/mnt/ssd/hw2/salvage-2100/`, unreviewed code from rate-limited workers):
`crownlte-max77705-otg.c` (gated G-OTG writer, SMBus to 0x69, reads-only without
`samsung,g-otg-armed`), `crownlte-max77705-usbc.c` (MCU status reader), PHY and muic diffs. The
writer's register claims spot-checked so far match 4.9 (CNFG_00 0x0a, OTG_ILIM 0x40); its
sequence (FSW 3 MHz, DISKIP, restore-on-off) and overcurrent polling, and the whole reader and
PHY diffs, are not verified. **Why not merged:** the instruction was to reuse only code I would
have written myself, which requires line-by-line verification against 4.9 that this stage did
not complete; it stays parked, nothing from it is in hw3.

## 3. NFC (design)

**4.9:** `drivers/nfc/sec_nfc.c` (S.LSI, `/dev/sec-nfc`: open/read/write/poll + ioctls for power
and firmware mode), DT `sec-nfc@27` on `hsi2c@108E0000` (USI08, a configurable USI in I2C mode,
clocks USI08/GATE_USI08), VEN = PCAL6524 P1_3, FIRM = P1_1 (the BT expander, BT_REG_ON = P0_7),
IRQ gpa1-2, CLK_REQ gpa2-6, OSC_NFC clock out, `VDD_NFC_1P8` with `ldo_control`. Consumer:
`android.hardware.nfc-service.sec`.

**FIRM is also the wake line (r1, corrected).** 4.9 `sec_nfc_parse_dt()` sets
`pdata->wake = pdata->firm` (`sec_nfc.c:711-712`). Normal operation uses it:
`SEC_NFC_WAKEUP` drives it high (`SEC_NFC_WAKE_UP` = 1) and takes the wakelock, `SEC_NFC_SLEEP`
drives it low and drops the wakelock, both only outside bootloader mode (`sec_nfc.c:576-591`).
Boot-mode sampling: `sec_nfc_set_mode()` (`sec_nfc.c:502-543`) always drives VEN low and FIRM low
first, raises FIRM only for `SEC_NFC_MODE_BOOTLOADER`, then VEN high after
`SEC_NFC_VEN_WAIT_TIME`: FIRM is the boot-mode strap at the VEN rise.

**Design:** one expander gpiochip owner (BT becomes a consumer; its I2C error latch and backoff
kept), the USI08 bus as the touch bus (SW_CONF to I2C), the misc device with the 4.9 ioctl ABI.
FIRM: the normal sleep/wake signalling is kept exactly as 4.9 (WAKEUP high, SLEEP low, outside
bootloader mode; the HAL relies on it); every VEN rise for normal mode (`SET_MODE` FIRMWARE, i.e.
mode 1) is preceded by VEN low + FIRM low as 4.9, so the chip samples FIRM low = normal boot
whatever the last WAKEUP left. Only the bootloader-entry sequence is gated: `SET_MODE`
BOOTLOADER (FIRM high before the VEN rise) is refused unless `samsung,g-nfc-fw-armed`
(**G-NFC-FW**, absent: the chip keeps the firmware 4.9 left; the HAL cannot update it); the
factory `SET_NPT_MODE` ON (raises FIRM 20 ms after VEN, not verified to be after the strap
sample) is refused the same way, NPT OFF is allowed. `VDD_NFC_1P8` through a
regulator consumer whose supply is absent unless **G-NFC-PWR** (exact LDO to be read from the 4.9
DT/regulator map first; the HRM also uses this rail as its I2C pull-up).

## 4. Build

- Config `crownlte-hw3.config` = `crownlte-hw2.config` + MMC, MMC_BLOCK, MMC_DW, MMC_DW_PLTFM,
  MMC_DW_EXYNOS, REGULATOR_CROWNLTE_ACPM_SD (+ PWRSEQ_EMMC/PWRSEQ_SIMPLE defaults).
- W=1 0/0: `dw_mmc.c` (r1), `dw_mmc-exynos.c`, `crownlte-acpm-sd.c`, `acpm_mfd.c`,
  `s2mps18-acpm.c`.
- r1: Image 0 warnings, 45e312f7; S2 guard pass. (hw3: 73099436.)
- r1 DTBs (36 dtc warnings each, as int10): trial `exynos9810-crownlte-romram-v23a-hw3` 0f7d6c30,
  daily `exynos9810-crownlte-hw3` bce6f8b4, gates-open check 22a760d3 (not packed); decompiled:
  trial/daily `no-1-8-v` and no UHS caps, gates-open `sd-uhs-sdr50`/`sd-uhs-sdr104` without
  `no-1-8-v` and `samsung,sd-rail-update`; all three carry sdr50 `<2 4>` / sdr104 `<0 3>`. hw2
  trial/daily (5e5cd3f4 / ac7ef6c2) and hw1 trial/daily (93157c30 / c68265a1) rebuild
  byte-identical. (hw3: f30e08b1 / c5d0f951 / 75bb4d32.)
- Pack `rom-ram/pack-romram-hw3-r1` (ramdisk build-37 unchanged: vold already has the fstab
  entry), PC `trial-romram-20261104\hw3-r1\` (the hw3 image is withdrawn).

## 5. Owner test plan

1. `dmesg | grep -iE "hw3 selftest|dwmmc|mmc0|sd rail|vqmmc"`: `sd-rails PASS ... (vmmc on|off)
   ... gate G-SD closed` (a FAIL line names the failed read or the undecodable register), the
   dw_mmc probe (ciu rate), and either a card (rails already on; `mmc0: new high speed SDHC/SDXC
   card`, never "ultra high speed" while G-SD is closed) or one
   "vmmc: enable needs a PMIC write: gate G-SD closed, refused".
2. With a card inserted at boot and the rails on: `ls /sys/devices/platform/11500000.dwmmc2/mmc_host/`,
   `cat /proc/partitions` (mmcblk0), Settings -> Storage shows the SD card (vold), read a file.
3. Remove/insert the card: card-detect events (gpa1-5) in dmesg; vold unmounts/mounts.
4. Opening G-SD is a later owner step: PMIC dump of 0x68/0x4A before and after insert/remove.

## 6. r1 (Sol R1 on d41662f16)

| # | Finding | Change |
|---|---|---|
| S1 | closed DT advertised UHS: a UHS card would be switched to 1.8 V that G-SD refuses | `exynos9810-crownlte-hw3-sd.dtsi`: `no-1-8-v`, no `sd-uhs-*`; `-armed.dtsi`: deletes `no-1-8-v`, adds SDR50/SDR104 |
| S2 | SDR50/SDR104 used the mainline SDR-timing-with-ciu-div drive | `dw_mmc-exynos.c`: 9810 per-mode timings from DT (4.9 `<3 0 4 2>` / `<3 0 3 0>`), tuned sample kept once tuned |
| S3 | vqmmc reference dropped on a failed disable | `dw_mmc.c`: `vqmmc_enabled` kept on failure, `vqmmc_off_failed` keeps the controller reset on the next power on |
| S4 | NFC design held FIRM low, but FIRM is the 4.9 wake line | section 3: normal SLEEP/WAKEUP kept, FIRM low at every normal VEN rise, only bootloader entry (and NPT ON) gated |
| S5 | OTG role from CC orientation | section 2: dwc3 from `PD_STATUS1.DataRole` qualified by attach; VBUS from the CC power role only |
| S6 | rail on/off was "== on" else off | `crownlte-acpm-sd.c`: `sd_decode()` on/off/-EIO incl. vsel; -EIO before both no-op paths |
| S7 | fine drive bits 23:22 not cleared | `dw_mmc-exynos.c`: 9810 CLKSEL update clears 23:22 (and ULP 30/19 as 4.9) |
| S8 | self-test printed PASS unconditionally | `crownlte-acpm-sd.c`: PASS only with both reads ok and decoded; else FAIL unavailable / FAIL unknown state |

Item 2 (OTG code) and item 3 (NFC code) are not in r1: left for the next round, now on the
corrected designs above.
