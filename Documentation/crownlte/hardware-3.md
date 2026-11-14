# crownlte hardware stage hw3: microSD (G-SD), OTG/PD/DP and NFC designs

Branch `crownlte-hw-3` from 54a8021ff (hw2, Sol-approved). Build only; nothing here has run on the
phone. Delivered: item 1 (microSD) complete. Items 2 (USB OTG) and 3 (NFC): design + review in
sections 2 and 3; no code merged (see "Why not merged").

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
- `exynos9810-crownlte-hw3-sd.dtsi`: the node **at the root** (the platform device and sysfs path
  `/devices/platform/11500000.dwmmc2`, which vold matches; under `soc@0` it would not), mainline
  timing cells `<sample drive>` = SDR `<0 2>`, DDR `<1 2>`, ciu-div 3, `cd-gpios` gpa1-5
  active low, `card-detect-delay` 200, the 4.9 pins, `vmmc-supply`/`vqmmc-supply`.
- `drivers/regulator/crownlte-acpm-sd.c` (`CONFIG_REGULATOR_CROWNLTE_ACPM_SD`): the two rails as
  regulators over ACPM. State is always read from the PMIC. A request for the state the rail is
  already in succeeds without a write; any change goes through the ACPM transport and is refused
  (-EPERM, logged once per kind) while G-SD is closed. Self-test line:
  `hw3 selftest: sd-rails PASS L31CTRL(0x68)=.. L2CTRL1(0x4a)=.., gate G-SD closed (read only)`.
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
| vqmmc LDO2 | L2CTRL1 0x4A | mask 0x3f: 3.3 V 0x3c / 1.8 V 0x00 | mode | 0x3c, mode | 0x00 |

Each request: the register is read first and the request refused unless vsel is the expected one
(0x28; 0x3c or 0x00) and the mode 0b00 or 0b11; the firmware read-modify-write (FUNC_UPDATE) then
the register is read back and must equal the merge, else -EIO. "On" requests: at most 20 per
60 s, then a backoff 10 s doubling to 5 min (never a per-boot end). Every change is reversed by
the opposite request. LDO2 CTRL2 (0x4B) is never written (4.9 did not either).

**Behaviour with G-SD closed:** a card works only if the boot firmware left both rails on at the
needed voltages (2.8 V / 3.3 V); otherwise the host logs the refused enable and no card appears.
UHS (1.8 V signalling) also needs G-SD (vqmmc voltage change).

**Risks:** the ciu clock is the legacy VCLK `MMC_CARD`; if its rate cannot be set/read through
the legacy CAL clock, the host computes a wrong bus clock (the log shows the actual rate). The
FSYS1 domain is on (UFS). Not hardware-tested.

## 2. USB OTG host, PD, DP/DeX (design)

**4.9:** `drivers/ccic/max77705_usbc.c` + `max77705_cc.c` + `max77705_pd.c` +
`max77705_alternate.c` (USB-C MCU at 0x25, opcode mailbox), `drivers/muic/max77705-muic.c`,
`drivers/usb/notify`, dwc3 role switching via the notifier, and the charger OTG boost in
`drivers/battery_v2/max77705_charger.c` (`CONFIG_CHARGER_MAX77705_OTG_LIMIT`).

**Design (to implement in the next stage):**
- Role detection read-only: CC status from the MCU's status registers (int10 `muic@25` already
  reads one); a sink attach with Rd on our CC = we are DFP -> host.
- dwc3: usb_role_switch from that state; device mode stays the default; any error -> device mode
  (adb must never regress). PHY host-mode setup as 4.9 (`phy-exynos9810-usbdrd.c`).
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

**Design:** one expander gpiochip owner (BT becomes a consumer; its I2C error latch and backoff
kept), the USI08 bus as the touch bus (SW_CONF to I2C), the misc device with the 4.9 ioctl ABI,
FIRM held low; the firmware-mode ioctl refused unless `samsung,g-nfc-fw-armed` (**G-NFC-FW**,
absent: the chip keeps the firmware 4.9 left; the HAL cannot update it); `VDD_NFC_1P8` through a
regulator consumer whose supply is absent unless **G-NFC-PWR** (exact LDO to be read from the 4.9
DT/regulator map first; the HRM also uses this rail as its I2C pull-up).

## 4. Build

- Config `crownlte-hw3.config` = `crownlte-hw2.config` + MMC, MMC_BLOCK, MMC_DW, MMC_DW_PLTFM,
  MMC_DW_EXYNOS, REGULATOR_CROWNLTE_ACPM_SD (+ PWRSEQ_EMMC/PWRSEQ_SIMPLE defaults).
- W=1 0/0: `dw_mmc-exynos.c`, `crownlte-acpm-sd.c`, `acpm_mfd.c`, `s2mps18-acpm.c`.
- Image 0 warnings, 73099436; S2 guard pass.
- DTBs (36 dtc warnings each, as int10): trial `exynos9810-crownlte-romram-v23a-hw3` f30e08b1,
  daily `exynos9810-crownlte-hw3` c5d0f951, gates-open check 75bb4d32 (not packed); hw2 trial/daily
  (5e5cd3f4 / ac7ef6c2) and hw1 trial/daily (93157c30 / c68265a1) rebuild byte-identical.
- Pack `rom-ram/pack-romram-hw3` (ramdisk build-37 unchanged: vold already has the fstab entry),
  PC `trial-romram-20261104\hw3\`.

## 5. Owner test plan

1. `dmesg | grep -iE "hw3 selftest|dwmmc|mmc0|sd rail"`: `sd-rails PASS ... gate G-SD closed`,
   the dw_mmc probe (ciu rate), and either a card (rails already on) or one
   "vmmc: enable needs a PMIC write: gate G-SD closed, refused".
2. With a card inserted at boot and the rails on: `ls /sys/devices/platform/11500000.dwmmc2/mmc_host/`,
   `cat /proc/partitions` (mmcblk0), Settings -> Storage shows the SD card (vold), read a file.
3. Remove/insert the card: card-detect events (gpa1-5) in dmesg; vold unmounts/mounts.
4. Opening G-SD is a later owner step: PMIC dump of 0x68/0x4A before and after insert/remove.
