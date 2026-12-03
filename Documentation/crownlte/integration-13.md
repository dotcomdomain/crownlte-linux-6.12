# crownlte integration 13: int12 + hw-4 (USB OTG host) + hw-5 (NFC)

Branch `crownlte-integration-13` from `crownlte-integration-12` aaefb69dd (int12 r1, Sol-approved
at R2). One branch merged: `crownlte-hw-5` 95d0aa80c (Sol-approved) = hw-3 + hw-4 + hw-5. int12
already has hw-1..hw-3, so the merge base is hw-3 623d1b257 and the merge brings exactly hw-4
(`hardware-4.md`) and hw-5 (`hardware-5.md`).

| Commit | What |
|---|---|
| fb5c8a100 | merge `crownlte-hw-5` 95d0aa80c, conflicts resolved (section 1) |
| e23129f39 | integration code: OTG host in the sleep arbiter, loglimits, NFC self-test token (section 2) |
| 9e4e4b8ae | DTBs and `crownlte-int13.config` (sections 3, 4) |
| (this doc) | `Documentation/crownlte/integration-13.md` |
| fbe13a2b1 | r1 (Sol R1-S1): OTG host rechecked at `.prepare` and syscore (section 12) |

Build-only: nothing here has run on the phone.

## 1. Conflicts and resolutions

| File | Conflict | Resolution |
|---|---|---|
| `drivers/soc/samsung/exynos9810-max77705-muic.c` | hw-4's USB-C state machine (`struct s9p_typec`, its own lock, a normal + a deferrable poll work, the gated boost and interrupt, `.shutdown`/resume) on the int10 path switch; int12's eff-1 poll alignment (`muic_poll_arm()`, `round_jiffies_relative()`) and sleep-1's arbiter read (`s9p_muic_global` + `s9p_muic_global_lock`, `exynos9810_max77705_bc_status()`) | hw-4's file with both. The path-switch poll uses `muic_poll_arm()`. **One instance**: published under the global lock at the end of probe (after the typec part, so `m->tc` is complete), cleared first in remove, before hw-4's teardown. **One lock order**: `s9p_muic_global_lock` -> the typec lock. The USB-C poll, its interrupt thread and its teardown take only the typec lock and never the global one; the arbiter takes the global one and, for the host read of section 2, the typec lock inside it. `exynos9810_max77705_bc_status()` (BC_STATUS, not a clear-on-read latch) does not touch the USB-C machine's state. |
| `include/soc/samsung/acpm_mfd.h` | `struct acpm_mfd_write_policy`: sleep-1's S-RTC fields (`update_exact`, `update_base`, `update_strobes`, `irq_masks`) + hw-3's `sd_rails` vs hw-5's `nfc_rail` and its LDO38 block | every field (g3d/touch/codec/shub rails, RTC gate, IRQ masks, SD, NFC); hw-5's LDO38 definitions before sleep-1's IRQ-mask block |
| `tools/testing/crownlte/max77705-typec-model/kshim.h` (no textual conflict) | the host model compiles the real driver, which now has sleep-1's and eff-1's code | the shim gains `DEFINE_MUTEX`, `READ_ONCE`, `MSEC_PER_SEC`, `round_jiffies_relative()` (exact delay), the sleep and loglimit headers (pass-through) |

Merged without conflicts, checked:
- `acpm_mfd.c`: the policy seal line keeps sleep-1's arguments; hw-3/hw-5's line follows ("microSD
  rail requests (gate G-SD) ..., NFC rail requests (gate G-NFC-PWR) ..."). The NFC rail request
  goes through the update path (exact LDO38 on-only request); sleep-1's write-allow path (RTC
  registers, exact IRQ-mask pairs) is unchanged. `s2mps18-acpm.c`: hw-5 reads
  `samsung,nfc-rail-update` (absent).
- **dwc3 move to the DT root.**
  - int12's `soc@0/usb@10c00000` node is property-for-property identical to hw-3's (decompiled
    DTBs), so hw-4's delete-and-recreate at the root loses nothing.
  - Nothing in the int12 DT chain references the old node or its path.
  - sleep-1's USB PHY check before deep reads PMU offsets (`samsung,usb-phy-pmu-offsets`), not
    the node.
  - The ROM-RAM PID1 enumerates `/sys/class/udc`, so it is name-agnostic. It sees
    `10c00000.dwc3` (the vendor UDC name).
  - int12 never changed dwc3, the USB PHY or their PM callbacks: hw-4's role fallback and PHY
    host settings come in unchanged.
- **Bluetooth and the expander owner.** int8's BT write-error backoff was already in the merge base,
  and int12 never changed `samsung-bcm43xx-bt.c`. hw-5 moves the expander logic into the owner
  (`crownlte-pcal6524.c`) with int8's semantics:
  - the same numbers (`EXP_XFER_ERR_BURST 1`, window 10 min, backoff 30 s doubling to 5 min,
    never a per-boot end);
  - a failed or differing validation latches the expander unsafe;
  - a failed transfer leaves the pin "uncertain" until validated;
  - BT keeps its states, BT_WAKE handling, self-test and logs.

  hw-5's one deliberate change: a P0_7 anomaly at probe refuses P0_7 only, instead of latching the
  whole expander, so NFC stays possible.

## 2. Integration code (e23129f39)

**Sleep arbiter vs the phone as USB host.**
- sleep-1 demotes deep to s2idle while a USB host (PC) is attached: BC_STATUS VBUSDET with
  SDP/CDP gives the `usb-host` veto. That stays.
- With the phone as host and G-OTG open, hw-4 holds the `max77705-otg` wakeup source while the
  boost is on, so there is no suspend at all.
- With G-OTG closed (int13), host mode still works with a self-powered device or a powered hub.
  There BC_STATUS may show no VBUS, and deep sleep would cut the bus. 4.9 held the dwc3-otg
  wakelock in host mode.
- New input `otg_host` and a new veto `E9810_VETO_OTG_HOST` ("otg-host"), appended because the
  veto bit numbers are ABI. They come from `exynos9810_max77705_otg_host()`, which returns 1 while:
  - the boost is on;
  - dwc3 host is requested, or dwc3 reports host (the short window right after a detach);
  - or the port is attached as DFP with host mode not given up.
- The deep request line prints `OTG host N`. s2idle stays allowed; xHCI and the device are
  suspended by the USB core.
- **r1 (Sol R1-S1): the late recheck.** The arbitration's snapshot can go stale. A USB-C poll
  between the arbitration and the freeze can request host mode for a self-powered device. With
  G-OTG closed no wakeup source is held, and dwc3's host suspend isolates the PHY, so the PHY check
  passes. Two rechecks close this:
  - `.prepare` (after the freeze; the USB-C work is frozen, so the answer is final for the
    cycle) calls `exynos9810_max77705_otg_host()` again;
  - syscore (interrupts off) reads `exynos9810_max77705_otg_host_cached()`, a lock-free copy the
    USB-C machine publishes after every poll, at probe and at teardown.

  Host requested or active refuses deep with the appended refusal `E9810_REF_OTG_HOST`
  (`otg-host-after-arbitration`): `-EBUSY`, the suspend is aborted, and the usual refusal
  streak/backoff applies. The next request is vetoed by `otg-host` while the host stays.
- Tests: `e9810-sleep-test` +5 checks (130):
  - the veto is appended;
  - host vetoes;
  - no USB-C part means no veto;
  - a PC host with the phone as device is `usb-host` only;
  - own VBUS with host role gives both vetoes.
- The typec host model checks a new invariant after every poll: VBUS on, dwc3 host requested or
  reported => the arbiter read says host. It held over 10.3 M polls of the 12 scenarios + 20 000
  storms.

**Loglimit (owner rule).** New routine lines:
- MAX77705: `BC_STATUS a -> b` (every cable plug; 32);
- USB-C (64): attach/detach/power role change, re-attach, non-USB CC state, `dwc3 role X
  requested`, `VBUS needed ... G-OTG closed`, PR_Swap, PD hold lines;
- sec-nfc (32): `NFC mode is : N` (every NFC on/off), `G-NFC-BL: command 1 ... forwarded`; a
  failed send is always logged.

Unlimited: every failure line, every gated MAX77705 write line, recovery lines (MCU readable
again, latches cleared), self-tests. No limit ends a function.

**NFC self-test and the trial token.** hw-5's self-test runs at probe, before `/dev/sec-nfc`
exists, in normal mode only (NCI CORE_RESET + CORE_INIT). It now claims the `crownlte-trial.h`
token. At probe (seconds after boot) no token trial runs; the first is the hw-2 thermal self-test
at 90 s. If the token is ever held, the self-test is skipped with `hw5 selftest: nfc SKIPPED: the
<holder> trial holds the token`: it is a report, and NFC function is unaffected. hw-4's `typec`
self-test line is a read at probe (no property, no token).

## 3. DT

New: the daily `exynos9810-crownlte-int13.dts`, the trial `exynos9810-crownlte-romram-v23a-int13.dts`,
`-int13-rtc.dts` and `-int13-nfcbl.dts`.

| | Daily `int13` | Trial `romram-v23a-int13` | `-int13-rtc` | `-int13-nfcbl` |
|---|---|---|---|---|
| base | int12 daily | int12 trial (A2 no-deadline gate, display trial 242 s, all int10-int12 trials) | int13 trial | int13 trial |
| hw-4: dwc3 at the root `usb@10c00000/dwc3@10c00000`, `dr_mode otg`, role switch default peripheral; MAX77705 `samsung,typec-roles`, cpu4 cap 1690000 kHz while VBUS on | yes | yes | yes | yes |
| G-OTG (VBUS boost), G-USBC-IRQ (MCU interrupt) | closed | closed | closed | closed |
| hw-5: PCAL6524 owner (no gpiochip; BT_REG_ON, NFC_FIRM, NFC_VEN), `nfc@27` on USI08 | yes | yes | yes | yes |
| NFC self-test (`samsung,nfc-selftest`) | no | yes (probe, token) | yes | yes |
| G-NFC-FW, G-NFC-PWR | closed | closed | closed | closed |
| **G-NFC-BL** (owner gate) | closed | closed | closed | **open** |
| PMIC IRQ + RTC wake alarm (S-RTC) | no | no | **yes** | no |
| bootargs | `panic=30 ro sched_verbose` | `+ no_console_suspend` | as trial | as trial |

Flattened-DTB check (`/mnt/ssd/int13/i13check.py`, phandle-aware; expected = base + every part's
delta, compared property by property):
- daily int13 = int12 daily + (hw3 -> hw4 daily) + (hw4 -> hw5 daily): 84 properties, **0
  mismatches**;
- trial int13 = int12 trial + (hw3 -> hw4 trial) + (hw4 -> hw5 trial): 85, **0 mismatches**;
- int13-rtc = int13 trial + (sleep1 trial -> sleep1-rtc): 9, **0 mismatches**;
- int13-nfcbl = int13 trial + (hw5 trial -> hw5-nfcbl): 1 (`samsung,g-nfc-bl-armed`), **0
  mismatches**;
- daily: no trial or self-test property except int10's A2 boots (25 s) and A3 check (20 s), card
  prerequisites as in int11/int12; no gate property; `/soc@0/usb@10c00000` absent, `/usb@10c00000`
  simple-bus with `dwc3@10c00000` otg / peripheral default; gpio-keys nodes `gpio_keys`, `hall`,
  `certify_hall`.
- dtc: 33 warnings each, the int12 36 minus the three of the removed soc@0 USB node (as hw-4).
  The int12 DTBs rebuilt from this tree are byte-identical to int12's.

The checker gained `iommu-addresses` in its phandle list: the framebuffer's first cell is a phandle
that hw-4/hw-5 renumber.

### 3.1 Trial timeline (trial DTB)

As int12 (integration-12.md section 3.1), plus probe-time reports:

| Time | Event | Kind |
|---|---|---|
| probe | `hw4 selftest: typec PASS ... G-OTG closed (read only), G-USBC-IRQ closed (polling 500/100 ms)`; the PCAL6524 owner dump and pin claims; `hw5 selftest: nfc PASS NCI version 0x10, CORE_INIT_RSP ...` (token); `/dev/sec-nfc: ...` | reports |
| 1-10 s | brightness, panel recovery 8 s, mDNIe 10 s | |
| 20 / 25 s | A3 check / A2 boots | self-tests |
| 90 s | hw-2 thermal self-test (token), A5 (reads) | |
| 130 / 160 s | audio PM / GPU PM trials | token |
| 180-240 s | idle-stats window 1 | token |
| 242 s | display power trial (~16 s) | token |
| 270-510 s | idle-stats windows 2-4 | token |
| > 510 s | one sleep test per boot | owner |
| 600 s CLOCK_MONOTONIC | ROM-RAM PID1 restart: **s2idle counts**, deep does not | |

Two MAX77705 polls run throughout. They are not trials and hold no token. (r1, Sol R1-S2: the
r0 text wrongly counted the second one as deferrable.)
- **USB-C poll (hw-4):** 500 ms on a **deferrable** timer while unattached or sink with nothing
  pending, so with no cable it does not wake an idle CPU. It uses a normal timer only while
  something is pending (500 ms) or while the phone is a VBUS source (100 ms).
- **MUIC path-switch poll (int10, eff-1 alignment):** 2 s on a **normal** delayed work, rounded to
  whole seconds (`round_jiffies_relative()`), so it shares wakeups with the other 1 s/2 s pollers.
  It still **wakes an idle CPU about every 2 s**, cable or not. That is eff-1's deliberate choice:
  re-applying the D+/D- switch after VBUS returns must not wait for unrelated CPU activity. It is
  on the efficiency follow-up list (section 12).

## 4. Config: `arch/arm64/configs/crownlte-int13.config`

`crownlte-int12.config` + the hw-4 and hw-5 deltas through `olddefconfig`. Diff vs int12, set
symbols:

```
-CONFIG_USB_DWC3_GADGET=y
+CONFIG_USB_DWC3_DUAL_ROLE=y              (hw-4)
+CONFIG_USB=y
+CONFIG_USB_ROLE_SWITCH=y
+CONFIG_USB_XHCI_HCD=y
+CONFIG_USB_XHCI_PLATFORM=y
+CONFIG_USB_STORAGE=y
+CONFIG_USB_UAS=y
+CONFIG_USB_HID=y
+CONFIG_USB_HIDDEV=y
+CONFIG_USB_ANNOUNCE_NEW_DEVICES=y
+CONFIG_USB_DEFAULT_PERSIST=y
+CONFIG_USB_AUTOSUSPEND_DELAY=2            (defaults of USB=y)
+CONFIG_USB_DEFAULT_AUTHORIZATION_MODE=1
+CONFIG_USB_NET_DRIVERS=y
+CONFIG_SND_USB=y
+CONFIG_CROWNLTE_PCAL6524=y               (hw-5)
+CONFIG_CROWNLTE_SEC_NFC=y
```
The file diff is +184/-7 lines (the new USB host menus' `is not set` lines). The whole
USB/HID/PCAL/SEC_NFC block is line-identical to `crownlte-hw5.config`.

## 5. Build and tests

Tree 9e4e4b8ae, `O=/mnt/ssd/int13/out`, `make ARCH=arm64 LLVM=-18`, config = `crownlte-int13.config`.

- **Full Image** from an empty output directory: rc 0. Its 73 warnings are all in the vendor Wi-Fi
  driver `bcmdhd_101_16` (as int11/int12, hw-4, hw-5); none elsewhere. A rebuild after the W=1
  pass gives 0 warnings; a re-make compiles nothing.
- **W=1** (`/mnt/ssd/int13/w1-i13.sh`, forced rebuild) on every C file int13 changes vs int12
  aaefb69dd, plus every includer of a header int13 changes (324 candidates). New in int13: a file
  is compiled only if this config's full build compiled it (its `.cmd` exists). 297 others (other
  SoCs' MMC/misc drivers, the S1 sensor hub, audio-a1) are skipped instead of being forced as in
  int12.
  - 25 compiled. **0 warnings, 0 errors** on 24: `exynos9810-max77705-muic.c`,
    `exynos9810-sleep.c`, `crownlte-sec-nfc.c`, `crownlte-pcal6524.c`, `samsung-bcm43xx-bt.c`,
    `dwc3/core.c`, `dwc3/drd.c`, `phy-exynos9810-usbdrd.c`, `dw_mmc.c`, `dw_mmc-exynos.c`,
    `dw_mmc-pltfm.c`, `crownlte-acpm-sd.c`, `acpm_mfd.c`, `s2mps18-acpm.c`, `rtc-s2mps18-acpm.c`,
    `sec_ts_y771.c`, `decon_drv.c`, `dpu_power.c`, `pinctrl-exynos.c`, `crownlte_shub_s2.c`,
    `exynos9810-audio-a3.c`, `exynos9810-audio-a4a.c`, `crownlte-s2dos05-diag.c`,
    `uid_sys_stats.c`.
  - Mali platform files via the kbase Kbuild directory: 6 compiled, 0/0.
  - The 25th, `cal-if.c` (unchanged since int7; an includer of `acpm_mfd.h`), has the
    pre-existing W=1 error of int12: `-Wmissing-prototypes` for its own
    `cal_dfs_set_rate_restore()`. Not fixed here.
- **Sensor-hub guard** `crownlte-shub-guard.sh s2`: rc 0.
- **DTBs:** 18 built (`rom-ram/src/build-dtb.sh`), 33 dtc warnings for the hw-4-based ones, 36
  for int12/hw3; composition check in section 3.
- **Host tests** (`/mnt/ssd/int13/tests-i13.sh`), all rc 0:

| Test | Result |
|---|---|
| shub-tlf | 84 PASS, 0 failures |
| e9810-eint | 102 checks, 0 failed |
| shub-s3-model | PASS |
| loglimit | PASS, 0 failed |
| rail-outcome | 864 cases, 0 failed |
| **e9810-sleep-test (sleep-1/2 + int13 otg-host)** | **130 checks, 0 failures** (int12: 125) |
| display-model-test (sleep-2) | 3,078,589 checks, 0 failures |
| panel-brt-test (sleep-2) | 198 checks, 0 failures |
| **sec-nfc-bl-test (hw-5)** | **52,534,941 checks, 0 failures** |
| **max77705 typec model (hw-4), the merged driver** | **12 scenarios + 20,000 storms PASS** (ASan/UBSan); coverage: VBUS on 965,739 polls, overcurrent 1,513,091, lost 285,154, fault 4,249,889, comm fallback 13,742, host given up 254,108, timed hold 241,283, edge hold 381,638, fields pending 969,437, dwc3 no role 12, **otg_host 10,305,595** (the new invariant) |
| audio-pm-model | PASS (23178 states) + 6 mutations caught |
| A5b r2 / r3 models | 15497 / 34267, 0 stalled |
| gen_mdnie (hw-2) | table data identical (one header comment line differs, as int12) |

## 6. Artifacts

Kernel build dir `/mnt/ssd/int13/ko` (`SHA256SUMS`):

| File | sha256 |
|---|---|
| Image | `f4f71b278acc57a63e19e8f7f2e2e6dc613ea95cd65975046719fda923acbd2d` |
| config (`crownlte-int13.config`) | `00f766de91941537471f1a693fab9605bfa29d127ab31663c3aa9d89b1cfed87` |
| DTB daily `exynos9810-crownlte-int13` (not packed) | `fc257bdb207b3e607f1fa177bba64339adef2d562b62543263b39f855602579f` |
| DTB trial `exynos9810-crownlte-romram-v23a-int13` | `6098aca9437fd9dacc69ac5eb97676d57495f1b692bbb1a97a0f3afffaba4af2` |
| DTB `-int13-rtc` | `f3d5db6503e5e89a844c4e7f1ff8a202b88ad718710b38e34da308740177bc7c` |
| DTB `-int13-nfcbl` | `e7ea1ab330490a6ae25bb36335c171afee1796c48664058a5d8a0216317384c0` |

Packs (`/mnt/ssd/int13/pack-i13.sh`, shim bbea959, ramdisk build-37 `8c6bdaee...`, parent
a8198be0, restore RECOVERY 8763860c, mode 0600, 68149248 bytes each). They contain device data:
do not publish.

| Pack | recovery.img | manifest.json | loader |
|---|---|---|---|
| `rom-ram/pack-romram-int13` | `184e105100755638989ea501bce207ba18c42700366df9ad64b85be7da8cb6d7` | `b86ea14bbc1a255b9d4a7b23c13f4a36e46f1e951187a49da06e89ec91d58a9b` | `6d45170d...` |
| `rom-ram/pack-romram-int13-rtc` (OWNER GATE S-RTC) | `585c218997edc0e6caac53ed66425d984608e0a36c01a1327341aa76ea530ca9` | `5ab9e3a2c2bd7376bfbf319c972f665eb4103eca6152a8529ad96a26c10f87b1` | `8c3a54cc...` |
| `rom-ram/pack-romram-int13-nfcbl` (OWNER GATE G-NFC-BL) | `d737b38d75904cddcd7642fd867e7b98c4a7f87b2e29410a0c270622c7b38280` | `1111bb4fcc9cf46957416e153e88384a600dada3d5ae403374b062bc50f03da2` | `86221bf1...` |

PC copies with `SHA256SUMS` and `PROVENANCE.txt`: `C:\Users\Patrick\tools\trial-romram-20261104\int13\`,
`...\int13-rtc\`, `...\int13-nfcbl\`.

## 7. Combined PASS checklist (trial DTB, ROM-RAM build-37)

Vehicle as before: ROM-RAM RECOVERY (shim bbea959, ramdisk build-37); restore RECOVERY 8763860c
afterwards. Finish by ~585 s on PID1's clock (`grep -m1 "now at" /proc/timer_list`; s2idle counts).

**int12 (integration-12.md section 7)**: every boot line there, the display power trial `2 PASS 0
FAIL` at ~242 s, `hw2 selftest` touch/display/thermal PASS, `hw3 selftest: sd-rails PASS`, the
sleep-1/2 lines; the sleep tests T1-T3 of int12 section 8 (screen off with every system sleep).
**Changed:** the deep request line reads `... (BC_STATUS N, OTG host 0, ...)`; with no cable,
`OTG host 0` and no `otg-host` veto.

**hw-4 (hardware-4.md section 5):**
1. Boot, no cable: `typec PASS ... G-OTG closed (read only), G-USBC-IRQ closed (polling
   500/100 ms)`; dwc3 probes as `10c00000.dwc3` in device mode; `ls /sys/class/udc` =
   `10c00000.dwc3`; **adb works** (ROM-RAM init binds whatever UDC exists).
2. PC cable: `attach: we are sink ... data role UFP`, role stays device, adb over USB works.
   Unplug: `detach (CC_STATUS0 00)`.
3. **OTG with a self-powered device** (powered hub, or a flash drive in a powered hub):
   - on attach: `attach: we are source ... DFP`, `VBUS needed (we are source): gate G-OTG closed`,
     `dwc3 role host requested (was device)`, `UTMI+ host mode`;
   - the device enumerates (`usb 1-1: new high-speed USB device`); a flash drive shows in
     Settings -> Storage, a keyboard types;
   - while host, a deep request (`echo deep > /sys/power/mem_sleep`, `echo mem`) logs `deep
     request: s2idle instead, vetoes otg-host`. That s2idle counts toward 600 s: keep it short
     (<= 10 s, power key).
4. **adb fallback:** unplug the OTG device: `dwc3 role device requested (was host)`, `UTMI+ device
   mode`; reconnect the PC: adb works again (the configfs gadget rebinds to the re-created UDC by
   name, no userspace action).
5. A bus-powered device with G-OTG closed: no enumeration (no VBUS), nothing else changes.
6. Absent: `teardown incomplete`, `MCU status unreadable`, `host mode given up`, `typec FAIL`.

**hw-5 (hardware-5.md section 9):**
1. `dmesg | grep -iE "pcal6524|P0_7|P1_|sec-nfc|VDD_NFC|bt selftest|hw5 selftest"`: the owner's
   probe dump and pin lines, `claimed by BT_REG_ON (bcm43xx)`, `claimed by NFC_VEN/NFC_FIRM
   (sec-nfc)`, the rail line, `/dev/sec-nfc: ... gate G-NFC-FW closed, G-NFC-BL closed, G-NFC-PWR
   closed`, `hw5 selftest: nfc PASS NCI version 0x.., CORE_INIT_RSP ...`.
2. **Bluetooth regression** (shared expander): BT on/off in Settings several times, pair/connect;
   each P0_7 write validated; no `UNSAFE`.
3. `ls -l /dev/sec-nfc` (nfc nfc 0660). Settings -> NFC on with G-NFC-BL closed: expected to fail
   (`SET_MODE bootloader refused: gates G-NFC-FW and G-NFC-BL closed`), nothing else changes.

**int13 integration:**
- the `deep request` line carries `OTG host`;
- no `nfc SKIPPED`;
- with OTG host mode: the `otg-host` veto (step 3 above).

**Absent:** WARN/BUG/lockdep, `FAILED at`, `REFUSED` (other than the gated NFC bootloader
refusal), `UNSAFE`, `teardown incomplete`, `fenced`, `NO ACK`, `INVALID`.

## 8. Sleep tests

As int12 section 8 (T1/T1b/T2/T3, budgets, PID1 clock), with no OTG device attached: the PC cable
gives the `usb-host` veto as before (T1 cable-in demotion check), and T2/T3 are run with the cable
pulled. Additional, optional (same boot as T1, by 570 s): with a self-powered OTG device attached,
`echo deep > /sys/power/mem_sleep; sleep 5; echo mem` -> `vetoes otg-host`, s2idle <= 5 s, power;
after the wake the device is still enumerated.

**eff-2 note** (the eff2 DTBs, `samsung,s2idle`, `efficiency-2.md` section 1): s2idle then suspends
timekeeping, so an s2idle no longer counts toward PID1's 600 s (it did in int11-int13, int11
section 12 row 13); the T1 budget only needs the awake time. Check
`/sys/devices/system/cpu/cpu*/cpuidle/state*/s2idle/usage` after T1: WFI-S2I (state 2) on cpu0-3,
C2 (state 1) on cpu4-7.

## 9. NFC: the owner's procedure (G-NFC-BL)

In this order; each step only after the previous one passed (hardware-5.md 2.5, 11.6, 12.6):
1. **4.9 version check** (phone booted into 4.9; nothing on 6.12):
   - `getprop nfc.fw.downloadmode_force` empty or 0;
   - logcat of one NFC start: `grep -iE "FW version|Image Version|Bootloader: Version|F/W
     Update|Updating mode|RF Version"`: chip version = image version (45.0.51) and no update lines;
   - the vendor firmware `sha256sum /vendor/firmware/nfc/sec_s3nrn82_firmware.bin` =
     `c62dae36bb5ea1db79d4e96ad3d0590aa2eba361784f0add03a14220fa2e0290` on both systems.
2. **6.12 self-test** on the **int13 trial** pack (G-NFC-BL closed): `hw5 selftest: nfc PASS NCI
   version 0x10, CORE_INIT_RSP ...` whose last bytes start **`45 00 51`** (the chip firmware
   45.0.51 = the image).
3. **Only then** the `int13-nfcbl` pack (OWNER GATE G-NFC-BL open):
   - the probe line `/dev/sec-nfc: ... gate G-NFC-FW closed, G-NFC-BL on (bootloader mode: command
     1 only), G-NFC-PWR ...`;
   - capture `adb logcat -b all -v time` and `dmesg -w | grep -iE "nfc|G-NFC"`, then Settings ->
     NFC on;
   - expected: no `refused` line, NFC stays on, an NDEF tag reads; toggling NFC off/on three times
     gives a new session each time;
   - `bootloader write of 8 bytes refused ... header 00 02 04 00`: the HAL wanted to update the
     chip; stop and report (the G-NFC-FW decision is the owner's);
   - `session timed out` / `deadline passed`: report with the logcat.
4. Bluetooth regression again, and a screen off/on with NFC on (sleep-2 + NFC).

## 10. Failure signatures (new in int13)

| Seen | Meaning |
|---|---|
| `deep request: s2idle instead, vetoes otg-host` | the phone is the USB host (or sources VBUS): deep would cut the bus; s2idle instead (4.9 never slept in host mode) |
| `deep refused: the phone became the USB host after the arbitration (OTG host 1)` / `... is the USB host at syscore` (r1) | host mode was requested between the arbitration and the freeze: this cycle is refused (-EBUSY); the next request gets the `otg-host` veto |
| `hw5 selftest: nfc SKIPPED: the <x> trial holds the token` | another trial held the token at NFC probe (not expected); the report is skipped, NFC unaffected |
| `typec FAIL setup` / `typec FAIL unavailable` | the USB-C part did not start / the MCU did not answer: the driver is the plain path switch (adb works) |
| `dwc3 role host not reached ... attempt N`, `host mode given up for this connection` | dwc3 did not confirm host 3 times; device mode until the data role leaves DFP or a disconnect |

hw-4/hw-5 signatures: their docs (hardware-4.md 2.x, hardware-5.md 12.3).

## 11. Risks

- R1: the `otg-host` veto is new integration code. It is conservative: any sign of host mode keeps
  deep sleep away. If dwc3's role switch is not yet registered at an attach, the role request
  waits, and the read uses the attach/DFP state then. A self-powered device in host mode now also
  blocks deep (4.9 behaviour).
- R2: dwc3 is now `dr_mode otg` (`USB_DWC3_DUAL_ROLE`) instead of peripheral-only. Its system
  suspend in device mode must still isolate the USB PHY before deep (sleep-1's late check
  `usb-phy-not-isolated` refuses otherwise). Untested on hardware; T2 shows it (a refusal is a late
  refusal with backoff, never a hang).
- R3: the MAX77705 lock order (global -> typec) is new; the typec lock can be held across I2C
  retries and the 50 ms boost-off wait, so the arbiter's read may wait that long (process context,
  suspend begin).
- R4: NFC wake: the NFC IRQ (gpa1-2) is not among the sleep driver's required wake bits; an NFC
  field during deep sleep is seen after the wake. s2idle is unaffected.
- R5 (carried): G-NFC-BL open forwards one undocumented bootloader command per session (the one
  the 4.9 HAL sends daily); everything else in bootloader mode is refused (hardware-5.md 12).
- R6 (carried from hw-4): attach while suspended (G-USBC-IRQ closed) is seen at the next wakeup.
- R7: the typec model and the arbiter tests check the host read; nothing models dwc3 + xHCI
  through a real s2idle with a device attached.
- Image hashes change on every relink; the packs record the Image they carry.

## 12. r1 (Sol R1 on b566a91a4)

| # | Finding | Change |
|---|---|---|
| S1 | the arbitration's OTG-host snapshot can go stale before the freeze: a USB-C poll can request host mode for a self-powered device (G-OTG closed, no wakeup source), dwc3's host suspend isolates the PHY, and the late PHY check passes | `.prepare` rechecks `exynos9810_max77705_otg_host()` after the freeze; syscore rechecks a lock-free cache (`exynos9810_max77705_otg_host_cached()`, published by the USB-C machine after every poll, at probe and teardown, `-ENODEV` after remove). Host requested or active -> refusal `E9810_REF_OTG_HOST` (appended). Pure helper `e9810_otg_late()`. `e9810-sleep-test` +9 checks (139), including the interleaving: arbitration without host -> deep allowed; host entry; prepare refuses; next request vetoed `otg-host`; deep again after the unplug; a second late refusal starts the 60 s backoff. Typec model: the cache equals the published state after every poll, and VBUS on or host requested => cache 1. |
| S2 | section 3.1 counted the MUIC path-switch poll as deferrable | wording fixed: the USB-C idle poll is deferrable, the path-switch poll is a normal 2 s aligned timer that wakes an idle CPU; follow-up below |

**Efficiency follow-ups (not in this build):**
- The MUIC path-switch poll (2 s normal timer, ~0.5 wakeups/s of an idle CPU, cable or not).
  - Options: make its idle state deferrable and switch to a normal timer only in the window
    around a VBUS change. A deferrable timer only delays the CONTROL1 re-apply until the next
    unrelated wakeup, which is what eff-1 avoided.
  - Or fold it into the USB-C machine, which already reads the MCU every 500 ms (deferrable) and
    sees attach/detach (BC_STATUS VBUSDET edge -> re-apply CONTROL1).
  - Or, once G-USBC-IRQ opens (owner gate), drop both polls to the 2 s backup and re-apply the
    switch from the interrupt (UIC_INT/CC_INT, as 4.9 did).
  - Constraint for any of them: the path switch (adb) must never wait for the USB-C part (hw-4
    design), and with the interrupt closed a VBUS return must still be seen promptly.
- The USB-C poll as a VBUS source (100 ms normal timer) is bounded by the session (G-OTG closed in
  int13: never).

**r1 build and tests** (code fbe13a2b1; DTBs and config unchanged):

- W=1 0/0: `exynos9810-sleep.c`, `exynos9810-max77705-muic.c`, and every built includer of
  `exynos9810-sleep.h` (`decon_drv.c`, `dpu_power.c`, `exynos-iommu.c`, `sec_ts_y771.c`,
  `pinctrl-exynos.c`).
- Image (incremental) 0 warnings; a re-make compiles nothing; S2 guard rc 0; config =
  `crownlte-int13.config`.
- Host tests all rc 0, as r0 except `e9810-sleep-test` 139 checks (r0 130). The typec model passes
  12 scenarios + 20 000 storms with the cache invariant; coverage is unchanged.

| File | sha256 |
|---|---|
| Image (`/mnt/ssd/int13/ko-r1`) | `1398d54986cd04a3d4e2a03ae6cd588d8ae14132c24acff76e96031945bb2000` |
| config | `00f766de...` (unchanged) |
| DTBs | unchanged: trial `6098aca9...`, `-rtc` `f3d5db65...`, `-nfcbl` `e7ea1ab3...`, daily `fc257bdb...` |
| `pack-romram-int13-r1` recovery.img / manifest | `0c9b95e8efd7e917d42d054ccc9ed541cb8b6c0c7ae022657ebb39107270b516` / `4d44391d02b06e9d023f97fe3869bb35c8e4d7172d52269c3eb162999cc83c81` (loader `fc8ccb44...`) |
| `pack-romram-int13-rtc-r1` (OWNER GATE S-RTC) | `ec87f5ddbac1655d7b807dbb4f35407a4aa98436a91d7f6a1ba62c5ec24bd7b3` / `a1b1762727e6186acbd0e1259e1ebbfd8142ee2d8290caf3164e8cdd220ce270` (loader `0bdea0c0...`) |
| `pack-romram-int13-nfcbl-r1` (OWNER GATE G-NFC-BL) | `0a486b6ebf39e5e1effaea89299c22266cb932db117bfeb9e3fec79d79509de9` / `08c301a75a81633bfc58a47113da56ccc037288d03c565607dd416f6261bcf44` (loader `b7fa119e...`) |

PC: `trial-romram-20261104\int13-r1\`, `\int13-rtc-r1\`, `\int13-nfcbl-r1\` (with `SHA256SUMS`
and `PROVENANCE.txt`). They replace the r0 images (deleted). The r1 test plan is section 7 plus:
the deep request with an OTG device attached gets the `otg-host` veto (unchanged), and no `deep
refused: ... USB host` line appears without one.
