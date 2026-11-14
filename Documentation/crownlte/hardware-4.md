# crownlte hardware stage hw4: USB OTG host (G-OTG, G-USBC-IRQ), R2-S1

Branch `crownlte-hw-4` from 623d1b257 (hw3 r1, Sol-approved). Build only; nothing here has run on
the phone. Delivered: R2-S1 (section 1) and USB OTG (section 2) complete. NFC (item 3) is not in
hw4 (section 4). r1 = Sol R1 fixes (section 6) and a host model of the USB-C state machine
(section 2.5); r2 = Sol R2 fixes (section 7).

| # | Item | Result | Hardware writes | Gate |
|---|---|---|---|---|
| 1 | R2-S1 vqmmc reference | done | none | - |
| 2 | USB OTG host: roles, PHY, VBUS | done | SoC: dwc3, USBCON PHY (role change); MAX77705: none while the gates are closed | **G-OTG**, **G-USBC-IRQ** closed |
| 3 | NFC | not in hw4 | none | G-NFC-PWR; G-NFC-FW refused |

## 1. R2-S1 / R1-S10: vqmmc reference only on a provider refusal

`drivers/mmc/host/dw_mmc.c` (power off) keeps `vqmmc_enabled` exactly when `regulator_disable()`
returns **-ECANCELED**, without a second hardware read. -ECANCELED is the documented "disable
refused, nothing consumed" errno of the crownlte SD provider (`crownlte-acpm-sd.c` `sd_disable()`):
every failure of its `ops->disable` (state read failed, undecodable state, gate G-SD closed, ACPM
update failed) is returned as -ECANCELED (the cause is logged), and the regulator core returns an
`ops->disable` error before it touches the consumer reference (`_regulator_disable()`: the
`_regulator_do_disable()` error returns before `use_count` and
`_regulator_handle_consumer_disable()`). The regulator core never returns -ECANCELED itself, and
these rails have no supply and no coupling, so the errno cannot come from a later step. Every other
error keeps the upstream behaviour (flag cleared): the core may have consumed the reference before
a voltage-balancing or supply error. The next power on then takes no second reference, the next
power off retries, and `vqmmc_off_failed` still resets the controller.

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
| source power transitions (r1) | PD_STATUS0, as source | 0x16 HARDRESET_RECEIVED / 0x19 HARDRESET_SENT: VBUS off, back after 760 ms (4.9 `vbus_hard_reset_work`); 0x06 Source_PD_SenderResponseTimer_Timeout: off, back after 800 ms; 0x18 Get_Vbus_turn_off: off until the next source edge (`max77705_pd.c:461-531`) |
| latches | UIC/CC/PD/VDM_INT 0x02..0x05 | clear-on-read; CC_INT CCStatI with an unchanged CCStat = detach + re-attach between two polls |
| USB killer guard | BC_STATUS 0x08 ChgTyp | DCP on a sink port -> no VBUS (`max77705_pd.c:196-203`) |

Status registers are read before the latches (a change between the two reads is then always
seen as a state change, never as a false re-attach).

- **dwc3 role** (`usb_role_switch`, DT `usb-role-switch = <&hw4_dwc3>`): host only while attached
  with DataRole DFP and host not given up for this connection, device otherwise; the data role of
  an unattached port is ignored (4.9 `current_pr == 0xFF`); detach -> device first, then VBUS off
  (4.9 order). dwc3 boots in device mode (`role-switch-default-mode = "peripheral"`); the role
  switch is looked up lazily, so the path switch (adb) never waits for it, and any setup failure of
  this part leaves the driver a plain path switch ("typec FAIL setup").
- **Role confirmation (r1, S4):** `usb_role_switch_set_role()` only queues the dwc3 mode work, so
  the requested role is read back (`usb_role_switch_get_role()`) 2 s after the request. dwc3
  itself now reports what it reached (section 2.2): a host whose init failed falls back to device,
  a failed init reports none. An unconfirmed host is re-requested; after 3 attempts host mode is
  given up for this connection (until the data role leaves DFP or a disconnect) and device is
  requested. Device is re-requested until dwc3 confirms it.
- **Power role -> VBUS only:** edge-triggered from CCStat (4.9 cc_SINK -> SNK + off, cc_SOURCE ->
  SRC + on) plus the PR_Swap messages and the source power transitions (holds) above. A powered
  dock that makes us DFP while we sink gets host mode without VBUS.
- **Disconnect (r2, S3):** only a successfully read CCStat **0** "no connection" is a disconnect
  (`tc_disconnect()`): it alone clears the protection latches, the PD holds, a given-up host and
  the last USB CC state. The other non-USB states (3 audio accessory, 4 debug accessory, 5 error,
  6 disabled, 7 RFU) get the safe state (device mode, VBUS off, retried every poll) but keep all
  of it (`tc_port_forget()`), so source -> error -> source does not re-enable a latched boost and
  is not a source edge.
- **Protection latches (r1, S3):** overcurrent, lost boost and fault (refused or failed "on",
  unreadable charger) are cleared only by that disconnect. A PR_Swap to source, a change-and-back
  seen through CCStatI, a non-USB CC state and a communication loss keep them; so a faulted
  accessory stays without VBUS until it is unplugged for at least one poll.
- **PD holds (r2, S6):** a timed hold (hard reset, response timeout) ends at its deadline, checked
  at the start of every poll in every state (also unreadable or not attached; the wakeup source
  is held until then); an edge hold (Get_Vbus_turn_off) ends at a source edge, i.e. CCStat SINK ->
  SOURCE against the last USB state, or a PR_Swap to source; both end at the disconnect. A
  PR_Swap to sink, a non-USB state and a communication loss or recovery keep them.
- **Communication fallback (r1, S3/S1; r2, S6):** three unreadable MCU polls in a row -> device
  mode and VBUS off, retried on every poll; latches, holds and the last CC state kept; the charger
  watch keeps running while VBUS is on (it does not wait for the MCU). On recovery the status is
  compared with the state before the loss: an unchanged SOURCE is not an edge.
- **Every disconnected poll reconciles (r1, S1):** device role (until confirmed), a failed boost
  off, a pending field restore; the wakeup source and CPU cap follow.
- **Polling** (G-USBC-IRQ closed): 500 ms on a deferrable timer while unattached or sink and
  nothing is pending (no wakeups of an idle CPU), 100 ms on a normal timer while we are source
  (PD events, overcurrent; shorter to end a hold on time), 500 ms on a normal timer while
  something is pending (role confirmation, boost off, field restore, MCU read failures);
  immediately on resume. Attach while the AP is suspended is seen at the next wakeup (4.9: the
  interrupt wakes it).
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
- dwc3 mode transitions (r1, S4; `drivers/usb/dwc3/core.c`, `drd.c`): a host init failure under
  a role switch whose default is the peripheral falls back to the peripheral (`dwc3_set_prtcap()`
  DEVICE + the device start, factored as `dwc3_mode_device_start()`); a transition whose init
  failed with no fallback leaves no role (`current_dr_role` 0, `dwc3_mode_failed()`), so the next
  request runs the whole transition again; the role switch `get` reports `USB_ROLE_NONE` for no
  role instead of the default mode.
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
- **Snapshot (r1, S2):** each field has its own pending flag; it stays pending until written back
  to the snapshot. A new session first finishes a pending restore and waits (no new snapshot, no
  boost) while it fails, so the OTG values never become the baseline.
- **Off path (r1, S8):** VBUS counts off as soon as the CNFG_00 clear is read back; a field
  restore failure is returned and stays pending (retried by every poll).
- Overcurrent: 4.9 BYP_I interrupt (`max77705_bypass_irq()`, `:1954-1990`); here DTLS_02 0xB5
  BYP_DTLS bit 0 is read every 100 ms while on -> boost off, latched until disconnect. CNFG_00
  found without OTG|BOOST while on (charger reset) -> latched off. **Charger reads failing (r1,
  S7)** 3 times in a row (monitor, the "on" checks or the snapshot) -> fault latch, boost off. 4.9
  also masked CHG_I/CHGIN_I and unmasked BYP_I in CHG_INT_MASK 0xB1 for that interrupt: not
  written (no charger interrupt consumer here).
- **Wake (r1, S5):** a wakeup source is held while the boost is on and while a timed VBUS return
  is pending, with or without G-USBC-IRQ: the overcurrent/lost watch is a poll on a freezable
  workqueue and the charger interrupt is not used, so the system must not suspend with the boost
  on. Power cost: no system suspend during an OTG session (the AP stays in its idle states; the
  attached device and the boost dominate the draw), and none at all without a VBUS session.
- 4.9 `max77705_set_otg_limit()` is a CPU cap, not a current limit: `charger,cpu_max_freq =
  <0 1690000>` -> the big cluster (cpu4 policy) max 1690000 kHz while the boost is on
  (`freq_qos` max request; DT `samsung,otg-cpu`, `samsung,otg-cpu-max-khz`). **r1 (S9):** the cap
  is installed before the boost; without a policy or with a failed request the boost waits
  (logged once, retried every poll, no latch).
- Every path that ends the session (disconnect, PR_Swap to sink, PD hold, communication fallback,
  remove, reboot/power off via `.shutdown`) switches the boost off and restores the fields.
- **Teardown (r1, S8):** remove/shutdown request device mode, then retry boost off, field restore
  and the interrupt-mask restore up to 3 times (20 ms apart); what still failed is logged
  ("teardown incomplete ... ownership given up") and the wakeup source and CPU cap are released.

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
written back exactly on remove, shutdown and setup failure, each kept pending until its write is
read back (r1, S8). With it the AP is woken by an attach or detach; the boost still holds its
wakeup source (S5).

### 2.5 Host model (r1)

`tools/testing/crownlte/max77705-typec-model/` (`make && ./model [storms]`): the real
`exynos9810-max77705-muic.c` compiled on the host against a small kernel shim (`kshim.h`), with a
simulated MCU (clear-on-read latches, CC/DataRole/PD messages, the interrupt line when G-USBC-IRQ
is open), charger (CNFG/DTLS registers, overcurrent, a charger reset clearing the boost), top
level (masks), dwc3 role switch (the mode work 150 ms after a request; host init failure falls
back to device, failed device init reports none), cpufreq QoS, wakeup source, and injectable read
and write failures. Built with ASan/UBSan. Invariants checked after every poll: no MAX77705 write
with a gate closed; the driver's VBUS state equals the charger's (unless write failures are
injected); VBUS on => wakeup source held and CPU cap installed, attached as source, no hold, no
latch, no communication fallback; no wakeup source without VBUS or a timed hold; a latch is
cleared only after an observed CCStat **0** (r2: the r1 model also counted states 3..7 as a
disconnect, which hid R2-S3); a PD hold ends only after an observed CCStat 0 or PR_Swap to source,
an edge hold also after a SINK observed while it existed or right before it, a timed hold also at
its deadline (r2); the poll is always scheduled. Twelve directed scenarios (`MODEL_SCEN=<name>`:
gate_closed, basic, latches, pd, retry_off, snapshot, dwc3, monitor, qos, teardown, and r2
`nonusb` = latched overcurrent through each of CC states 3..7 and back to SOURCE, `comm_hold` =
edge hold across a comm loss with an unchanged SOURCE and across error -> SOURCE, sink -> source
edge, timed hold across a comm loss not ended early, timed holds ending in a non-USB state and
with the MCU unreadable throughout, swap to sink keeping a hold) and 20000 random storms
(attach/detach/non-USB CC states/swap/PD messages/overcurrent/charger reset/read and write
failure bursts/dwc3 failures/QoS loss, random timing, gates random), each followed by a heal +
disconnect that must settle to: boost off, the three fields equal to their boot values, dwc3
device, no wakeup source, no cap. Result (r2): all PASS; every state is reached (polls with VBUS
on 0.97 M, overcurrent latched 1.5 M, lost 0.29 M, fault 4.2 M, comm fallback 14 k, host given up
0.25 M, timed hold 0.24 M, edge hold 0.38 M, fields pending 0.97 M, dwc3 no role 12). Built
against the 4c5f786eb driver, `nonusb` and `comm_hold` (and the storms) FAIL. The model found
two real bugs before r1 was committed: a detach during a PD hold left the wakeup source held, and
the charger watch paused while the MCU was unreadable.

## 3. Build

- W=1 0/0: `dw_mmc.c`, `phy-exynos9810-usbdrd.c`, `exynos9810-max77705-muic.c`,
  `crownlte-acpm-sd.c`, `dwc3/core.c`, `dwc3/drd.c`.
- Full build from a clean O= (623d1b257 with the hw3 config): 73 warnings, all in the vendor
  `bcmdhd_101_16` Wi-Fi driver (pre-existing). r1 Image (incremental on that tree) 0 warnings,
  sha256 9b2f6861 (hw4: 37bf9d89); a second make compiles nothing. S2 guard pass.
  `crownlte-hw4.config` is stable under olddefconfig.
- DTBs (r1 changes no DT): trial `exynos9810-crownlte-romram-v23a-hw4` e1d7bddb, daily
  `exynos9810-crownlte-hw4` ed2c588e, gates-open check f90c7085 (G-SD + G-OTG + G-USBC-IRQ, not
  packed): 33 dtc warnings each = the hw3 36 minus the three "not a phandle reference" warnings
  of the removed soc@0 usb node, nothing new. hw3 (0f7d6c30 / bce6f8b4), hw2 (5e5cd3f4 /
  ac7ef6c2) and hw1 (93157c30 / c68265a1) trial/daily rebuild byte-identical. Decompiled:
  trial/daily have the root `usb@10c00000` / `dwc3@10c00000` (otg, role switch, default
  peripheral) and muic@25 with `samsung,typec-roles` and no gate property or interrupt;
  gates-open adds both gates, the gpa1-6 interrupt and its pinctrl.
- Host model: 12 scenarios + 20000 storms PASS (ASan/UBSan); r2 scenarios FAIL on 4c5f786eb.
- r2: Image 20e1d0d5 (r1: 9b2f6861); W=1, guard and DTBs as below.
- Pack `rom-ram/pack-romram-hw4-r2` (ramdisk build-37 unchanged), PC
  `trial-romram-20261104\hw4-r2\`.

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
7. r1: with the device in host mode, unplug and replug within ~0.5 s: `CC changed and back between
   polls: re-attach`; dmesg has no "teardown incomplete"; `cat /sys/class/usb_role/*/role` matches
   the `dwc3 role ... requested` lines.

## 6. r1 (Sol R1 on d90ccf8a0)

| # | Finding | Change |
|---|---|---|
| S1 | failed detach cleanup never retried | every disconnected / fallback poll reconciles role, boost off and field restore; the wakeup source and cap follow (`tc_safe_state()`, end of `tc_poll_locked()`) |
| S2 | a new session could re-snapshot OTG values | a pending restore is finished first; no snapshot or boost while it fails (`tc_otg_on()`) |
| S3 | latches cleared by PR_Swap and by the comm fallback | latches cleared only by an observed "no connection"; comm fallback separate from a detach (`tc_port_forget()` keeps latches) |
| S4 | role switch request taken as done | dwc3: host failure falls back to device, failed init = no role (`core.c` `dwc3_mode_device_start()`/`dwc3_mode_failed()`, `drd.c` get NONE); driver confirms via `get_role`, host given up after 3 (`tc_role_reconcile()`) |
| S5 | boost on across suspend without a watch | wakeup source held while the boost is on or a timed return is pending, with or without the interrupt (`tc_ws_update()`) |
| S6 | PD hard reset / Get_Vbus_turn_off ignored | 0x16/0x19 off + 760 ms, 0x06 off + 800 ms, 0x18 off until the next source edge; cancelled by disconnect, gated by the latches (`tc_pd_message()`) |
| S7 | charger watch read failures ignored | 3 in a row -> fault latch, boost off (`tc_otg_read_failed()`) |
| S8 | teardown hid restore failures | off/restore/mask restore return errors, per-field and per-mask pending, bounded teardown retries then "ownership given up" (`tc_otg_off()`, `tc_irq_restore_masks()`, `tc_stop()`) |
| S9 | CPU cap failure only warned | the cap is installed before the boost; the boost waits for it (`tc_otg_qos()` returns its result) |
| S10 | dw_mmc inferred the refusal from a second read | provider returns -ECANCELED for every pre-consumption failure; dw_mmc keeps ownership exactly for it (section 1) |

## 7. r2 (Sol R2 on 4c5f786eb)

| # | Finding | Change |
|---|---|---|
| S3 | latches cleared by every non-SINK/SOURCE CC state (error, disabled, ...), and the model's disconnect rule hid it | only CCStat 0 is a disconnect (`tc_disconnect()`); states 3..7 get the safe state and keep latches, holds, the last CC state and a given-up host (`tc_port_forget()`); model rule fixed, scenario `nonusb` |
| S6 | communication recovery forgot the port and so cleared PD holds | recovery keeps the state and compares; holds end only at the disconnect, a source edge (SINK -> SOURCE against the last USB state, or PR_Swap to source; a swap to sink keeps them) or the deadline, which is now checked in every state; scenario `comm_hold` |
