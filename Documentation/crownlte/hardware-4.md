# crownlte hardware stage hw4: USB OTG host (G-OTG, G-USBC-IRQ), R2-S1

Branch `crownlte-hw-4` from 623d1b257 (hw3 r1, Sol-approved). Build only; nothing here has run on
the phone. Delivered: R2-S1 (section 1) and USB OTG (section 2) complete. NFC (item 3) is not in
hw4 (section 4).

| # | Item | Result | Hardware writes | Gate |
|---|---|---|---|---|
| 1 | R2-S1 vqmmc reference | done | none | - |
| 2 | USB OTG host: roles, PHY, VBUS | done | SoC: dwc3, USBCON PHY (role change); MAX77705: none while the gates are closed | **G-OTG**, **G-USBC-IRQ** closed |
| 3 | NFC | not in hw4 | none | G-NFC-PWR; G-NFC-FW refused |

## 1. R2-S1: vqmmc reference only on a provider refusal

`drivers/mmc/host/dw_mmc.c` (power off): `vqmmc_enabled` is kept only when `regulator_disable()`
returned **-EPERM and** `regulator_is_enabled()` still reads the rail on. crownlte-acpm-sd returns
-EPERM only from `ops->disable` when gate G-SD refuses, and the regulator core returns an
`ops->disable` error before it touches the consumer reference (`_regulator_disable()`: the
`_regulator_do_disable()` error returns before `use_count`/`_regulator_handle_consumer_disable()`).
Every other error, including one after the reference was consumed (voltage balancing, upstream
supply), keeps the upstream behaviour (flag cleared). The vqmmc rail here has no supply and no
coupling, so on this board -EPERM cannot come from those later steps; the `is_enabled` check also
rejects a -EPERM that left the rail off. A provider read failure (-EIO from the ACPM read before
the refusal) takes the upstream path: the reference stays counted as with any upstream provider
error (the rail then stays on until the next successful disable; nothing unsafe).

## 2. USB OTG host

**4.9:** `drivers/ccic/max77705_cc.c` / `max77705_pd.c` / `max77705_usbc.c` (MCU at 0x25),
`drivers/usb/dwc3/otg.c` (host/gadget start), `drivers/phy/phy-exynos-usbdrd.c` +
`phy-exynos-usb3p1.c`, `drivers/battery_v2/max77705_charger.c` `max77705_set_otg()` (VBUS boost),
DT `usb@10c00000 { dwc3@10c00000 }`, vendor fstab
`/devices/platform/10c00000.usb/10c00000.dwc3* voldmanaged=usb:auto`, vendor init UDC
`10c00000.dwc3`.

**Salvage review** (`gekko:/mnt/ssd/hw2/salvage-2100/`): the PHY diff was verified line by line and
taken (below, with the crownlte 4.9 references); the separate `crownlte-max77705-usbc.c` reader
was not used (a second driver cannot bind the MCU client the path switch already owns, and its
role came from the CC orientation); `crownlte-max77705-otg.c` was rewritten into the MCU owner
with the 4.9 sequence re-verified: its register claims were right, its "overcurrent from polling"
and "restore what was there" choices are kept, its missing USB-killer guard, CPU cap and the
PR_Swap handling are added.

### 2.1 Roles (read only): `drivers/soc/samsung/exynos9810-max77705-muic.c`

The existing MCU owner (int10 path switch, unchanged) gets, only with DT `samsung,typec-roles`:

| Read | Register (0x25) | Use (4.9) |
|---|---|---|
| attach + power role | CC_STATUS0 0x0A CCStat[2:0] | 1 SINK, 2 SOURCE = attached; 0 and 3..7 = not a USB attach (`max77705_cc.c` cc_No_Connection/cc_SINK/cc_SOURCE) |
| data role | PD_STATUS1 0x0D bit 7 | 0 UFP, 1 DFP (`max77705_pd.c:712-786`, `include/linux/ccic/max77705.h:80,177`) |
| PR_Swap | PD_STATUS0 0x0C, when PD_INT PDMsgI | 0x1A SRCTOSWAP / 0x1B SWAPTOSNK -> sink, 0x1D SWAPTOSRC -> source (`max77705_pd.c:534-553`) |
| latches | UIC/CC/PD/VDM_INT 0x02..0x05 | clear-on-read; CC_INT CCStatI with an unchanged CCStat = detach + re-attach between two polls |
| USB killer guard | BC_STATUS 0x08 ChgTyp | DCP on a sink port -> no VBUS (`max77705_pd.c:196-203`) |

Status registers are read before the latches (a change between the two reads is then always
seen as a state change, never as a false re-attach).

- **dwc3 role** (`usb_role_switch`, DT `usb-role-switch = <&hw4_dwc3>`): host only while attached
  with DataRole DFP, device otherwise; the data role of an unattached port is ignored (4.9
  `current_pr == 0xFF`); detach -> device first, then VBUS off (4.9 order). Three unreadable polls
  in a row = detach (device, VBUS off). dwc3 boots in device mode (`role-switch-default-mode =
  "peripheral"`); the role switch is looked up lazily, so the path switch (adb) never waits for it,
  and any setup failure of this part leaves the driver a plain path switch ("typec FAIL setup").
- **Power role -> VBUS only:** edge-triggered from CCStat (4.9 cc_SINK -> SNK + off, cc_SOURCE ->
  SRC + on) plus the PR_Swap messages. A powered dock that makes us DFP while we sink gets host
  mode without VBUS.
- **Polling** (G-USBC-IRQ closed): 500 ms on a deferrable timer while unattached or sink (no
  wakeups of an idle CPU), 100 ms on a normal timer while we are source (PR_Swap, overcurrent),
  500 ms while a role switch or a field restore must be retried; immediately on resume. While the
  boost is on a wakeup source is held (a detach must be seen). Attach while the AP is suspended is
  seen at the next wakeup (4.9: the interrupt wakes it).
- Self-test: `hw4 selftest: typec PASS CC_STATUS0=.. PD_STATUS1=.., G-OTG closed (read only),
  G-USBC-IRQ closed (polling 500/100 ms), cpu4 cap 1690000 kHz while VBUS on` or `typec FAIL
  unavailable` (MCU read errors) / `typec FAIL setup`.

### 2.2 dwc3 and PHY

- DT `exynos9810-crownlte-hw4-usb.dtsi`: the soc@0 `usb@10c00000` (snps,dwc3) is replaced by the
  4.9 layout at the root, `usb@10c00000` (simple-bus) with `dwc3@10c00000`: devices
  `10c00000.usb/10c00000.dwc3` = the vendor fstab path (vold manages USB storage) and the vendor
  UDC name `10c00000.dwc3`. The ROM-RAM init enumerates `/sys/class/udc`, so it is name-agnostic.
  Same properties as int10 (high-speed, quirks, clocks) + `dr_mode = "otg"`, `usb-role-switch`,
  `role-switch-default-mode = "peripheral"`. After a host session the 6.12 gadget bus rebinds the
  configfs gadget to the re-created UDC by its `UDC` name (adb returns without userspace action).
- `phy-exynos9810-usbdrd.c` `set_mode` (dwc3 calls it after the host start / before the gadget
  start): host = 4.9 `phy_exynos_usb_v3p1_config_host_mode()` (`phy-exynos-usb3p1.c:616-634`:
  UTMI DP/DM pull-downs on, FORCE_BVALID/FORCE_VBUSVALID off, HSP VBUSVLDEXTSEL/VBUSVLDEXT off,
  applied by 4.9 `otg.c:320-327` for is_not_vbus_pad boards) + the crownlte host tune column
  (`hs_tune` `<dev host>`: tx_pre_emp 3, tx_vref 7, rx_sqrx 6, compdis 7, tx_res 1, tx_rise 1);
  device = the init values (4.9 re-inits the PHY for the gadget). A PHY re-init in host mode
  (resume) re-applies the host values.
- Config `crownlte-hw4.config` = hw3 + USB (host), USB_ROLE_SWITCH, USB_DWC3_DUAL_ROLE (was
  GADGET), USB_XHCI_HCD/PLATFORM, USB_STORAGE, USB_UAS, USB_HID, USB_HIDDEV,
  USB_ANNOUNCE_NEW_DEVICES, USB_DEFAULT_PERSIST.
- High speed only (as int10): the SuperSpeed/DP combo PHY stays powered down; USB 3 devices run
  at 480 Mb/s. DP alt mode / DeX: not in hw4 (needs PD VDMs, gate G-PD).

### 2.3 VBUS boost, gate G-OTG (DT `samsung,g-otg-armed` on muic@25; absent)

4.9 `max77705_set_otg()` (`max77705_charger.c:886-975`), charger I2C 0x69, every write a
read-modify-write of the field only, the register re-read right before and read back after
(-EIO unless the field reads as written), counted in the MAX77705 write counter the read-only
battery monitor reports:

| Step | Register | Write | 4.9 |
|---|---|---|---|
| checks | CNFG_06 0xBD, DTLS_00 0xB3, BC_STATUS (0x25) 0x08 | none: CHGPROT[3:2] must be 0b11 (4.9 would unlock: refused instead), CHGIN_DTLS != 3 (no external VBUS), WCIN_DTLS != 3 (4.9 first lowers the wireless pad to 5 V: refused instead), ChgTyp != DCP | `check_charger_unlock_state()`, `max77705_check_wcin_before_otg_on()`, USB killer |
| on 1 | CNFG_02 0xB9 OTG_ILIM[7:6] | 01 = 900 mA | charger init, `CONFIG_CHARGER_MAX77705_OTG_LIMIT=y` (`:1030-1034`) |
| on 2 | CNFG_08 0xBF FSW[1:0] | 00 = 3 MHz | `:926-928` |
| on 3 | CNFG_12 0xC3 DISKIP[0] | 1 = skip mode off | `max77705_set_skipmode(0)` |
| on 4 | CNFG_00 0xB7 | `|= 0x0A` (OTG[1] + BOOST[3]) | `CHG_CNFG_00_OTG_CTRL` (`:934-936`) |
| off 1 | CNFG_00 0xB7 | `&= ~0x0A`, then 50 ms | `:938-942` |
| off 2 | CNFG_08, CNFG_12, CNFG_02 | the field values read before "on 1" | 4.9 forces 1.5 MHz / auto skip and keeps 900 mA; restoring what was there leaves no lasting change |

- A failure in "on" undoes the steps done (CNFG_00 cleared if set, fields restored) and latches
  until detach; a failed CNFG_00 clear keeps the boost counted on and is retried every poll.
- Overcurrent: 4.9 BYP_I interrupt (`max77705_bypass_irq()`, `:1954-1990`); here DTLS_02 0xB5
  BYP_DTLS bit 0 is read every 100 ms while on -> boost off, latched until detach. CNFG_00 found
  without OTG|BOOST while on (charger reset) -> latched off until detach. 4.9 also masked
  CHG_I/CHGIN_I and unmasked BYP_I in CHG_INT_MASK 0xB1 for that interrupt: not written (no
  charger interrupt consumer here).
- 4.9 `max77705_set_otg_limit()` is a CPU cap, not a current limit: `charger,cpu_max_freq =
  <0 1690000>` -> the big cluster (cpu4 policy) max 1690000 kHz while the boost is on
  (`freq_qos` max request; DT `samsung,otg-cpu`, `samsung,otg-cpu-max-khz`).
- Every path that ends the session (detach, PR_Swap to sink, unreadable MCU, remove, reboot/power
  off via `.shutdown`) switches the boost off and restores the fields.

**Closed (delivered):** nothing is written; with a source attach the driver logs once "VBUS
needed (we are source): gate G-OTG closed"; host mode works with a self-powered device or a
powered hub/Y cable.

### 2.4 MCU interrupt, gate G-USBC-IRQ (DT `samsung,g-usbc-irq-armed` + `interrupts-extended`
gpa1-6 + its pinctrl; all absent)

4.9 `max77705,irq-gpio = <&gpa1 6 1>`, `IRQF_TRIGGER_LOW | IRQF_ONESHOT` (`max77705-irq.c`).
Open: refused on a PASS1 PMIC (PMICREV 0x66:0x01 < 2; 4.9's PASS1 dummy-read clear not ported);
the three mask registers are saved, then (1 = masked):

| Register | Write |
|---|---|
| 0x25 CC_INT_M 0x0F | bit 0 CCStatI -> 0 |
| 0x25 PD_INT_M 0x10 | bit 7 PDMsgI, bit 5 DataRoleI -> 0 |
| 0x66 INTSRC_MASK 0x23 | bits 3:0 -> 0111 (USBC unmasked; CHG, TOP, FG masked: nobody serves them) |

The threaded handler runs the same poll (which reads, and so clears, the four USB-C latches); a
storm (> 100 per second) disables the interrupt and falls back to polling. The saved masks are
written back exactly on remove, shutdown and setup failure. With it the AP is woken by an attach
or detach and no wakeup source is held while the boost is on.

## 3. Build

- W=1 0/0: `dw_mmc.c`, `phy-exynos9810-usbdrd.c`, `exynos9810-max77705-muic.c`,
  `crownlte-acpm-sd.c`, `dwc3/core.c`, `dwc3/drd.c`.
- Full build from a clean O= (623d1b257 with the hw3 config): 73 warnings, all in the vendor
  `bcmdhd_101_16` Wi-Fi driver (pre-existing); hw4 Image (incremental on that tree) 0 warnings,
  sha256 37bf9d89; a second make compiles nothing. S2 guard pass. `crownlte-hw4.config` is stable
  under olddefconfig.
- DTBs: trial `exynos9810-crownlte-romram-v23a-hw4` e1d7bddb, daily `exynos9810-crownlte-hw4`
  ed2c588e, gates-open check f90c7085 (G-SD + G-OTG + G-USBC-IRQ, not packed): 33 dtc warnings
  each = the hw3 36 minus the three "not a phandle reference" warnings of the removed soc@0 usb
  node, nothing new. hw3 (0f7d6c30 / bce6f8b4), hw2 (5e5cd3f4 / ac7ef6c2) and hw1 (93157c30 /
  c68265a1) trial/daily rebuild byte-identical. Decompiled: trial/daily have the root
  `usb@10c00000` / `dwc3@10c00000` (otg, role switch, default peripheral) and muic@25 with
  `samsung,typec-roles` and no gate property or interrupt; gates-open adds both gates, the gpa1-6
  interrupt and its pinctrl.
- Pack `rom-ram/pack-romram-hw4` (ramdisk build-37 unchanged), PC `trial-romram-20261104\hw4\`.

## 4. NFC (not in hw4)

The corrected design of hardware-3.md section 3 stands; the port (sec_nfc misc device on USI08,
the expander gpiochip owner with BT as a consumer, the NFC rail behind G-NFC-PWR after the 4.9
regulator map, FIRM/wake as 4.9 with bootloader entry and NPT ON behind the refused G-NFC-FW) is
the next stage.

## 5. Owner test plan

1. Boot, no cable: `dmesg | grep -iE "hw4 selftest|typec|role|UTMI|dwc3"`: `typec PASS ...
   G-OTG closed`, dwc3 probes as `10c00000.dwc3` in device mode; `ls /sys/class/udc` =
   `10c00000.dwc3`; adb works (ROM-RAM init binds whatever UDC exists).
2. PC cable: `attach: we are sink ... data role UFP`, role stays device, adb over USB works.
   Unplug: `detach (cc no connection)`.
3. OTG adapter + **self-powered** device (powered hub, or a flash drive in a powered hub): `attach:
   we are source ... DFP`, `VBUS needed ...: gate G-OTG closed`, `dwc3 role device -> host`,
   `UTMI+ host mode`, the device enumerates (`usb 1-1: new high-speed USB device`); a flash drive
   appears in Settings -> Storage (vold path); a keyboard types. Unplug: `dwc3 role host ->
   device`, `UTMI+ device mode`; then reconnect the PC: adb works again (gadget rebound).
4. A bus-powered device with G-OTG closed: no enumeration (no VBUS), nothing else changes.
5. Opening G-OTG (owner step, trial DTB with `samsung,g-otg-armed`): dump 0x69 0xB7/0xB9/0xBF/0xC3
   before, during and after a session; during: CNFG_00 & 0x0A = 0x0A, OTG_ILIM 01, FSW 00,
   DISKIP 1; after: the "before" values. Overcurrent test only with a current-limited load.
6. Opening G-USBC-IRQ: `cat /proc/interrupts | grep max77705-usbc` counts on attach/detach and
   stays still otherwise; dump 0x25 0x0F/0x10 and 0x66 0x23 before and after a reboot (restored).
