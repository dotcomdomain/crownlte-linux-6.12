# crownlte integration 16: chg-49 merged, G-POWEROFF (4.9 power-off)

Branch `crownlte-integration-16` from int15 `9d67c92bb` (fix rounds 1-6 + the Sol R7 S20 doc fix),
worktree `/mnt/ssd/int16` on gekko. Build only; nothing here has run on the phone.

Integration 16 does two things:
- it merges `crownlte-chg-49` `ecf913540` (the charger gates, fix round 6, plus the Sol R7-S4
  comments). This resolves int15 Sol R7 S19;
- it adds **G-POWEROFF**, an owner gate for 4.9's power-off (chg-49 Sol R7 S3). It is armed in
  trial DTBs only.

**The daily DTB is int14 r6's plus one bootargs parameter** (`exynos9810-crownlte-int14`,
`40b0a143...` from `0158130bf`): r6's `50db2a14...` with only `/chosen/bootargs` extended by
`firmware_class.path=/vendor/firmware`, as on 4.9 (section 10). Up to `6f8054904` it was rebuilt
byte-identical to r6's. Every gate of int15, chg-49 and int16 is armed only in the trial DTBs
(section 5).

## 0. Never ship the int14 r6 daily kernel

The int14 r6 daily kernel (with its daily DTB: G-CHG-RESTART open, G-POWEROFF absent) has two
daily-driver defects. Both are fixed or gated here:

1. **S19 (int15 Sol R7, also present in int14 r6):** at unbind/shutdown,
   `mx_chg_restart_unbind()`'s restoration sets CNFG_00 CHG back to the probe value while the
   input is in undervoltage or overvoltage. Its restoration exception skips every input and
   policy check.
   - Fixed by the merge: chg-49 fix round 6's rule is that the owed CHG-on at unbind/shutdown
     happens only after an authorized last poll, as 4.9. It never happens with a kick fault or a
     chg-49 safety stop; otherwise CHG stays cleared.
   - That CHG-on goes through `mx_chg_restart_on()`, whose input re-check under the shared
     CHG_CNFG lock now has no bypass.
   - This is code in `max77705-ro-battery.c`, so it applies with the daily DTB too
     (G-CHG-RESTART is open there).
2. **No power-off (chg-49 Sol R7 S3):**
   - The DT selects PSCI 0.1, which installs no power-off. The syscon-poweroff node exists, but
     `CONFIG_POWER_RESET_SYSCON_POWEROFF` is off. So no power-off handler is registered.
   - `reboot(POWER_OFF)` therefore becomes a halt: CPUs spin, charger supervision stops (the
     battery monitor's polls ended at device shutdown).
   - The CL0 watchdog, deliberately left armed across shutdown, resets the phone about 30 s later
     into a normal boot.
   - The phone never powers off, and a cable-connected power-off never reaches LPM (off-mode)
     charging.
   - The int16 kernel with the daily DTB still behaves like this: G-POWEROFF is closed there until
     its attended test passes (RUN-SHEET section "int16").

So the int14 r6 kernel must not be shipped as the daily. The daily candidate is this branch's
kernel with the int14 r6 daily DTB, plus each gate once its attended test passed.

## 1. Commits

| Commit | Area | Subject |
|---|---|---|
| `5a5591a7f` | merge | Merge branch 'crownlte-chg-49' into crownlte-integration-16 (43 chg-49 commits, `bd60e7ca8`..`ecf913540`) |
| `5ef4fc892` | G-POWEROFF | soc: samsung: exynos9810-diagnostic-restart: G-POWEROFF, 4.9 power-off (int16) |
| `f0f2e7700` | DT | arm64: dts: exynos: crownlte: G-POWEROFF gate and the int16 trial DTBs |
| (this file) | docs | Documentation: crownlte: integration-16.md |

The packs (section 6) are built from `f0f2e7700`. Later commits are documentation only.

## 2. Merge ledger (crownlte-chg-49 into int15 9d67c92bb)

- Merge base `f7647c1e7` (int14 r6).
- 43 chg-49 commits:
  - the owner gates G-CHG-CURRENT and G-CHG-CV (`bd60e7ca8`);
  - the trial DTBs chg49-5v and chg49-hv (`3477ab3e5`);
  - chg-49 fix rounds 1-6 and the int15 CNFG_00/CNFG_02 lock port (`13225f43c`, `8888aa0f7`);
  - tests and documentation (`Documentation/crownlte/charger-49.md`).
- 14 files changed against int15, +5039/-135.

Conflicts were resolved with `/mnt/ssd/chg49-tools/resolve7.py`, the resolver that chg-49 Sol R7
checked on its own merged tree:

| File | Resolution |
|---|---|
| `include/linux/soc/samsung/exynos9810-max77705-muic.h` | int15's (`git checkout --ours`): the shared CHG_CNFG lock, the USB-C event hook, the gate state API |
| `drivers/power/supply/max77705-ro-battery.c` | chg-49's `struct mx_ro` (int15's `restart_restore` dropped) and chg-49's `mx_chg_restart_unbind()` (fix round 6). int15's `restart_restore` bypass in `mx_chg_restart_on()` is removed, so its input re-check covers every CHG-on, the unbind's included |
| `tools/testing/crownlte/kick49-mutants.sh` | chg-49's three unbind mutants + int15's lock mutants |
| `tools/testing/crownlte/kick49-test.py` | the dead `restart_restore` stub field removed |
| `tools/testing/crownlte/bat-chg-on-unplug-test.py` (int15) | the unbind cases E-K and the mutants follow the merged rule (CHG left cleared without an authorized last poll; a kick fault or a chg-49 safety stop keeps it cleared) |
| `Documentation/crownlte/integration-15.md` | the sentence about the restoration flag |

After the merge:
- there are 0 conflict markers;
- `restart_restore` survives only in `charger-49.md`, which describes the merge;
- the only C file changed against int15 is `max77705-ro-battery.c`, and no header changed.

## 3. G-POWEROFF: 4.9's power-off

### 3.1 What 4.9 does (`/root/crownlte-hid-kernel`)

`drivers/staging/samsung/sec_reboot.c` `sec_power_off()` is installed as `pm_power_off` (:224). It
runs from `machine_power_off()` with IRQs off and the other CPUs stopped:
1. It finds the power key: the first `/gpio_keys` child with `linux,code = KEY_POWER`, which is
   gpa2-4. Without one it returns and never powers off.
2. It samples the sources **once**, before its loop: sec_battery's cached `ac` ONLINE, `ac`
   WATER_DETECT, `usb` ONLINE and `wireless` ONLINE. No I2C is involved; the values can be up to
   a poll old.
3. It then loops, once per second (`mdelay(1000)`):
   - **Source, or five failed tries:**
     - `INFORM2` (PMU 0x14060808) = `SEC_POWER_OFF` (0); INFORM3 is not written;
     - `flush_cache_all()`;
     - `mach_restart()` = `exynos_reboot()` (`drivers/soc/samsung/exynos-reboot.c`): ACPM STOP
       (`exynos_acpm_reboot()`), the DFD clears if PMU 0x500 bit 0 is set, then SWRESET
       (PMU 0x400) = 1.
   - **Key released** (raw level 1, active low):
     - `exynos_acpm_reboot()`;
     - `exynos_pmu_update(PS_HOLD_CONTROL 0x330C, BIT(8), 0)`: PS_HOLD goes low and the PMIC cuts
       the power;
     - `++poweroff_try`.
   - **Key held:** "PowerButton is not released"; it waits without a bound.
4. There is no S2MPS18 or other PMIC write on this path.
5. The `!lpcharge` condition in the source is under a Kconfig symbol that does not exist, so
   powering off in LPM with a cable reboots into LPM again.

sboot (N960FXXU9FVG2, disassembled; see `/mnt/ssd/int16-notes/poweroff-research.md` and
`roadmap/forced-reset-boot-selection.md`):
- **INFORM2:** `0x12345678` means "normal reset, do not enter LPM mode". Any other value lets the
  charger checks run.
- **Charger check:** with a charger present at entry and again 500 ms later: "charger is ok, LPM
  boot". sboot then shows `lpm.jpg`, appends `androidboot.mode=charger` to the cmdline and boots
  **BOOT**.
- **No charger after the reset:** the boot goes on normally.
- **Recovery over LPM:** `s5p_check_reboot_mode` first turns INFORM3 `0x1234567X` into PARAM
  REBOOT_MODE. PARAM REBOOT_MODE 4 (a RECOVERY trial) sets the recovery flag, and that flag
  cancels LPM.
- **Cable into an off phone:** the PMIC powers on by ACOK, INFORM is lost, and with REBOOT_MODE 0
  this takes the LPM path.

### 3.2 What 6.12 does

- **Gate closed** (every DTB without G-POWEROFF, the daily included): no power-off handler; halt,
  then the watchdog (section 0).
- **Gate armed** (`samsung,g-poweroff-armed` on `/diagnostic-restart@14060000`): the
  diagnostic-restart driver registers two sys-off handlers at priority 255, above PSCI's
  `SYS_OFF_PRIO_FIRMWARE`, because 4.9 replaced `pm_power_off` outright. A registration failure
  leaves the gate-closed behaviour.

**`SYS_OFF_MODE_POWER_OFF_PREPARE`** (process context, after device shutdown):
1. It finds the key as 4.9 does: `/gpio_keys`, KEY_POWER, polarity from the GPIO flags. The GPIO
   is gpio-keys'; it is only read, never requested. A GPIO that can sleep is not used.
2. **Source check:** it reads the MAX77705 charger status on `samsung,poweroff-charger-bus` (I2C
   0x69):
   - registers INT_OK 0xb2, DTLS_00 0xb3 and CNFG_00 0xb7; reads only, none clear-on-read;
   - **source:** CHGIN_OK with CHGIN_DTLS valid, or WCIN_OK with WCIN_DTLS valid (the battery
     monitor's input re-check rule), with the VBUS boost (CNFG_00 OTG|BOOST) off;
   - a source is confirmed by a second read 500 ms later, as sboot does;
   - **fallback:** if the charger is unreadable, 4.9's own test is used: `ac`, `usb` or
     `wireless` ONLINE.
3. **ACPM STOP**, by the reset policy (`diagnostic_stop_locked()`): best effort with
   `EXYNOS9810_DIAGNOSTIC_ORIGINAL_RESET=y`, as configured and as 4.9. The restart path uses the
   same function, with unchanged behaviour.
4. **Reset permission:** a reset is permitted if CAL is up, the chip revision is unchanged and the
   STOP policy allows it. A source without that permission gives a PS_HOLD power-off instead.

**`SYS_OFF_MODE_POWER_OFF`** (IRQs off, other CPUs stopped):
- **Source:**
  - INFORM3 = `0x12345670` (normal), INFORM2 = 0;
  - both are read back, then the DFD preparation, then both are read again;
  - SWRESET.
  - If anything is not confirmed it does not reset; it takes the PS_HOLD path instead.
- **No source:** once per second, while the power key is released, it clears PS_HOLD_CONTROL
  bit 8 (all other bits kept, bit 31 EN included).
  - After five tries, or 60 s with the key held, it does the INFORM2 0 reset.
  - If that reset is not permitted, it spins until the watchdog fires.

**Differences from 4.9, each for a reason:**

| Difference | Reason |
|---|---|
| INFORM3 written normal before the LPM reset | In a RECOVERY trial, PARAM REBOOT_MODE is 4 and sticky. sboot reads INFORM3 first and sets REBOOT_MODE 0, so LPM is not cancelled by the recovery flag. Without a trial, sboot already has REBOOT_MODE 0, so the write changes nothing. |
| Source read fresh, VBUS boost excluded, confirmed after 500 ms | 4.9's cached ONLINE can be a poll old: a stale "source" after an unplug would reset into a normal boot instead of powering off; a stale "none" would power off with a cable in. The phone's own OTG boost is not a source (4.9 does not call an OTG cable online). |
| Key wait bounded at 60 s | 4.9 waits forever. Here the still-armed watchdog ends a long hold at about 30 s anyway: a normal boot. |
| No usable key GPIO: no wait | 4.9 would hang (it returns without powering off). |
| No water detection | 6.12 has none. 4.9 treats water as a source, so the LPM reset. |
| Charger shutdown writes | 4.9's charger driver writes CNFG_00=0x04, CNFG_09, CNFG_10 and CNFG_12 at shutdown. The RO battery monitor keeps the unbind rule of `charger-49.md` 2.6; this gate does not change it. |

**Host test:** `tools/testing/crownlte/poweroff-test.py` builds the real functions against a model
of the PMU, the charger, the supplies, the power key and the PMIC.
- Both STOP policies: 597 + 599 checks, 0 failures.
- **22/22 mutants caught:**
  - INFORM3 or INFORM2 wrong;
  - no confirm read, boost or DTLS ignored, WCIN dropped;
  - PS_HOLD whole-register write, no key wait, polarity ignored, no try limit, no key bound;
  - no DFD, reset permission ignored, no STOP;
  - no cached fallback, or one that ignores errors;
  - adapter or OF node leak, a key that can sleep allowed, a missing CAL check;
  - a registration leak, the restart STOP policy changed.

### 3.3 LPM (off-mode charging): what runs where

- **Today (trials):** the LPM reset goes to sboot. sboot boots BOOT, which is Lineage with its 4.9
  kernel, into the Lineage charger (`vendor.charger` =
  `android.hardware.health-service.samsung --charger`). LPM charging during a trial therefore runs
  on 4.9. The trial verifies 6.12's part: the decision, the INFORM values, the reset and the
  power-off.
- **Trial limitation for "cable into an off phone":**
  - A 6.12 PS_HOLD power-off leaves PARAM REBOOT_MODE 4, and the kernel cannot clear it (only
    sboot's INFORM3 path does).
  - The next power-on, by key or by cable, therefore boots RECOVERY. The shim sees a cold entry
    and bounces to a normal boot: Lineage starts, not LPM.
  - This disappears once 6.12 is in BOOT (no trial, REBOOT_MODE 0).
  - A shim change could make it work in trials: read `sec_debug.pwronsrc` from the sboot cmdline
    and bounce with INFORM2 0 on an ACOK power-on. Not done; it is the owner's decision.
- **What a 6.12 LPM boot would still need** (when 6.12 is flashed to BOOT; not guessed further):
  1. **Charging across s2idle:**
     - the Lineage charger runs with `ro.charger.enable_suspend=true`;
     - the RO battery monitor kicks the MAX77705 charger watchdog from its poll, every 10 s;
     - in s2idle the kick stops, and the charger stops after about 80 s
       (`roadmap/suspend-design.md`).
     - A wakeup for the kick, or refusing suspend in LPM, is needed.
  2. **`androidboot.mode=charger` is parsed by nothing in 6.12.** 4.9's `lpcharge` uses are absent:
     - LPM battery thresholds and currents;
     - touch and wacom not loaded;
     - the NFC action skipped;
     - OTG refused;
     - the RTC alarm path.
  3. G-POWEROFF in that DT (power-off from the charger UI on unplug).
  4. Water detection; 4.9's extra supplies (ps, otg, max77705-charger/-fuelgauge, mfc-charger).
     They are optional for the charger UI.
- **What already fits:**
  - `max77705-ro-battery` provides battery/ac/usb/wireless with the properties the charger reads;
  - the DPU fbdev implements blank/unblank (the charger UI uses minui on fbdev, no backlight
    sysfs);
  - gpio-keys provides KEY_POWER.

## 4. Trial deployment notes

- **Trigger:** in the ROM-RAM trial, Lineage runs in PID1's container (`CLONE_NEWPID`).
  - Android's "Power off" and `reboot -p` therefore only end the container through
    `reboot_pid_ns()`. PID1 then restarts at its deadline into a normal boot; that is not a
    G-POWEROFF result.
  - The attended test triggers the kernel power-off directly: `echo o > /proc/sysrq-trigger`.
    This is sysrq "o", which calls `kernel_power_off()`: reboot notifiers, device shutdown, the
    G-POWEROFF prepare and handler. A write to the trigger file ignores the sysrq mask.
  - On a 6.12 BOOT (no container), the Android power-off reaches the same function.
- **End state:** a G-POWEROFF trial ends with the phone off or in LPM, not in Lineage.
  `run-trial.sh` restores RECOVERY only once Lineage answers on adb within `RETURN_SECS`, so the
  owner boots the phone again first (RUN-SHEET section "int16").

## 5. DTBs

All are built with `build-dtb.sh` (`KSRC=/mnt/ssd/int16`, `KO=/mnt/ssd/int16-out`).

| DTB | sha256 | Content |
|---|---|---|
| `exynos9810-crownlte-int14` (daily) | `50db2a14882c1565...` | int14 r6's, byte-identical; gates G-CHG-RESTART, G-NFC-BL (as r6); no int15/chg-49/int16 gate or self-test. **From `0158130bf`: `40b0a1432365ae9a...`, the same plus `firmware_class.path=/vendor/firmware` in `/chosen/bootargs` (section 10)** |
| `romram-v23a-int14` (trial base) | `17650d5aba5fb174...` | int14 r6's, byte-identical |
| `romram-v23a-int15-{gates,haptic,led,sd,otg}` | as int15 | byte-identical to int15's |
| `romram-v23a-int14-chg49-5v` / `-hv` | `e075f7707f9bbd2b...` / `9e80a0cd629ba143...` | 5v = chg-49 r9's |
| `romram-v23a-int16-gates` | `5ad00b31c531e13e...` | int14 r6 trial + int15's four gates with self-tests + `g-chg-49.dtsi` + `g-poweroff.dtsi` |
| `romram-v23a-int16-chg` | `831ba1f640b3ef59...` | int14 r6 trial + `g-chg-49.dtsi` (= chg49-5v apart from /model) |
| `romram-v23a-int16-poweroff` | `97c4f96c8e65f718...` | int14 r6 trial + `g-poweroff.dtsi` |

`/mnt/ssd/int16-tools/i16check.py` (phandle-aware) checks:
- the daily is r6's and carries no new gate;
- int16-chg = the chg49-5v delta (0 mismatches);
- int16-poweroff = exactly `samsung,g-poweroff-armed` and
  `samsung,poweroff-charger-bus = </soc@0/usi@143600c0/i2c@14360000>`;
- int16-gates = the union of the int15-gates, chg and poweroff deltas (0 conflicts, 0 overlap,
  0 mismatches);
- per DTB, the owner-gate and self-test scan is exactly the intended set. **PASS.**

dt-bus-check: 5 DTBs, 0 findings.

G-CHG-HV (`g-chg-49-hv.dtsi`) is in no int16 pack.

The hashes above are the DTBs as built at `f0f2e7700` (and `6f8054904`) and as packed in section 6.
From `0158130bf` the daily and the four int16 trial DTBs also carry
`firmware_class.path=/vendor/firmware` in `/chosen/bootargs`; their new hashes are in section 10. The
packs of section 6 keep the DTBs they were built with.

## 6. Build, tests, packs

**Build:**
- `make O=/mnt/ssd/int16-out ARCH=arm64 LLVM=-18`; config `crownlte-int14.config` (olddefconfig
  identical; the new `I2C=y` dependency of `EXYNOS9810_DIAGNOSTIC_RESTART` is met).
- The merge base build had 73 warnings, all vendor bcmdhd as before.
- At `f0f2e7700`: rc 0 and 0 new warnings; a re-make compiles nothing; shub guard rc 0.
- W=1: 0 warnings on `max77705-ro-battery.c` (the merge's only changed C file), on
  `exynos9810-max77705-muic.c` and on `exynos9810-diagnostic-restart.c`.
- Image `45e00ef417e00805f17aad0b6a188d12d5cf2c08a5c895df20b3116fe5ae25a8`.

**Host tests** (`/mnt/ssd/int16-tools/tests-i16.sh`, the int15 suite plus chg-49's and int16's),
all PASS:
- int15's full suite, including:
  - the typec model on both paths with its mutants and must-FAIL runs;
  - max77705-pmic, sd-power-model (18/18) and sd-rail-policy;
  - the old-code must-FAIL reproductions.
- kick49-test PASS: 3060 random sequences, 0 mismatches; kick49-mutants 54/54 (chg-49's three
  unbind mutants + int15's lock mutants).
- bat-otg-closed-test PASS, 4/4 mutants.
- bat-chg-on-unplug-test (adapted to the merged unbind rule) PASS: 0 bad CHG-on writes, 7/7
  mutants. It fails on `058e218ab` as before.
- chg49-test 74 PASS lines: 1500 random sequences, 0 violations; chg49-mutants 84/84.
- poweroff-test 597/599 checks, 22/22 mutants.
- i16check PASS.

**Packs** (ramdisk build-41 `9c899d79...`, `romram-adb-audio-pid1` 04d7074, 600 s; shim
`bbea9590`; parent `a8198be0`; restore RECOVERY `8763860c`):

| Pack | recovery.img sha256 | DTB |
|---|---|---|
| `pack-romram-int16-poweroff` | `c7100f5d36301ddfb42e114c397825f19f117774e46fc25eb8b04e98545ad2f3` | int16-poweroff `97c4f96c` |
| `pack-romram-int16-chg` | `7e763008e2b023d5f2beb10ea0a2bc08a1b3a4b705a23747bba4c5dc5c7f9469` | int16-chg `831ba1f6` |
| `pack-romram-int16-gates` | `7a39708b5aa9186af8083bc48f876bc0c503198af1a1c54f9c0383c954710cd8` | int16-gates `5ad00b31` |

Each pack is 68,149,248 bytes and has `PROVENANCE.txt` and `SHA256SUMS`. The PC copies are in
`C:\Users\Patrick\tools\trial-romram-20261104\int16-{poweroff,chg,gates}\`.

## 7. Test plan (RUN-SHEET section "int16")

Run order:
1. **`int16-poweroff`:**
   - power off without a cable: fully off, Power boots;
   - power off with the cable in: LPM charging, still charging after more than 2 min (past the
     charger watchdog);
   - a cable into an off phone: in a trial, a normal boot is expected (section 3.3).
2. **`int16-chg`:** chg-49's attended run (`charger-49.md` section 6) on the merged kernel.
3. **`int16-gates`:** only after the single packs (int15's four, int16-chg, int16-poweroff)
   passed.

## 8. Open points

- **The trial cable-into-off-phone LPM path:** needs REBOOT_MODE 0 at the power-off (6.12 in BOOT)
  or the shim change of section 3.3. Owner decision.
- **6.12 as the LPM kernel:** section 3.3, items 1-4.
- **sboot details not mapped:**
  - which PMIC status bits its helpers test (power key versus ACOK, SMPL);
  - whether a power-key cold boot with a cable goes LPM or normal;
  - whether SWRESET with INFORM2 0 and no charger boots normally (read from the disassembly,
    not run).
- **4.9's charger shutdown writes** (CNFG_00=0x04, ...): not mirrored. The battery monitor's unbind
  rule stands (`charger-49.md` 2.6).

## 9. Unattended sleep test (test-only switches; never in the daily DTB)

**Owner decision 2026-11-17:** there will be no attended sleep session, and only the Power-key wake
is left for daily use. So that the sleep claims can still be proven, one unattended trial boot
(pack `int16-sleepu`) runs with the phone on the PC cable the whole time and proves:
- s2idle entry and exit;
- a deep sleep longer than 60 s with the CL0 watchdog kept armed (60 s), without a watchdog reset,
  resumed in the same boot;
- S-RTC alarm wakes from s2idle and from deep (the S-RTC owner gate).

The run steps and greps are in the RUN-SHEET section "int16-sleepu".

| Commit | Subject |
|---|---|
| `b28cd5ac6` | soc: samsung: exynos9810-sleep, power: max77705-ro-battery: unattended sleep test switches (trial only) |
| `6f8054904` | arm64: dts: exynos: crownlte: int16-sleepu trial DTB (unattended sleep test) |

### 9.1 What keeps a phone on the PC cable awake, and what was relaxed

| Holder | What it does | In the test |
|---|---|---|
| `max77705-chg-wdt` wakeup source (battery monitor) | Held while the charger watchdog kick runs, i.e. while charging: the kick runs from the poll, which stops in suspend, and the charger stops charging ~80 s without it. | **Relaxed** by `samsung,trial-suspend-on-charger` (battery-monitor@36): the wakeup source is not registered, nothing else changes. The charger watchdog ends the charge ~80 s into the deep step; the first poll after the wake kicks again, and G-CHG-RESTART restarts it (CHG_DTLS b, 4.9's off/on). That path is exercised. `kick_dead` latches only when CNFG_06 bits 7:2 change (a sleep gap cannot latch it); the RUN-SHEET checks that the expiry did not change them. |
| Sleep arbiter `usb-host` veto (BC1.2 SDP/CDP) | Every deep request with a USB host attached becomes s2idle (4.9 never slept with a USB host: it held the dwc3-otg wakelock). | **Relaxed** by `samsung,trial-deep-on-usb-host` (/exynos9810-sleep): that veto bit alone. `usb-unknown`, `otg-host`, the other vetoes and every late check stay, the USB PHY isolation (`usb-phy-not-isolated`) included. |
| USB gadget (dwc3 + configfs ACM/NCM) | Holds no wakeup source. Its system suspend (`dwc3_gadget_suspend()`, `dwc3_core_exit()`) disconnects from the host and powers the PHYs off (PMU isolation), in s2idle and deep alike. | Nothing relaxed. The PC sees the device leave while the phone sleeps and enumerate again after. PID1 caches its output and reopens `ttyGS0`; `romram-capture.ps1` reopens the COM port; adb over NCM is not used after the screen-off. |
| MUIC (`max77705-otg` wakeup source, `.prepare` refusal) | Only with the VBUS boost on (G-OTG). | Not involved: G-OTG is closed, and a PC is a host. |
| PID1 serial writes | Block while the host is not reading; PID1 is frozen like every task in suspend (interruptible tty wait). | Not involved. |
| `power_supply_changed()` | A short `pm_stay_awake()` until its work runs. | Not involved. |
| Android | Display on: screen-off is needed; "stay awake while charging" (default off; the trial's /data is a RAM tmpfs). | The PC helper `romram-sleepu.ps1` (non-root adb shell) sets `stay_on_while_plugged_in` 0 if needed and sends KEYCODE_SLEEP (223). The screen timeout would do the same later. |

**Why these switches never go into the daily DTB:**
- **Sleeping on the charger without the kick hold** stops the charge every ~80 s of sleep until the
  next wake. That breaks charging overnight; 4.9 woke every 30 s while charging, the daily keeps
  the hold.
- **Deep with a USB host attached** drops the PC's USB session every sleep. 4.9 never did it.
- **The plan** changes the sleep mode and arms alarms on its own.

All three are DT-only, absent from every daily and non-sleepu DTB (sucheck below).

### 9.2 The trial plan (`samsung,trial-sleep-plan = <0 15 1 15>`)

Until r15 the plan was `<0 45 1 120>`. On the r15 run every step was woken early: the Lineage health
HAL keeps a 60 s CLOCK_BOOTTIME_ALARM timerfd armed while on the charger, so its alarm came before the
plan alarm. From r16 both steps are 15 s, inside that window, so each step can be woken by its own alarm.
The cost: a 15 s deep step is shorter than the 60 s CL0 watchdog timeout, so step 2 cannot PASS. It
ends INCONCLUSIVE `watchdog-not-tested` when everything else holds. The 15 s steps prove the S-RTC
wake from s2idle and from deep, not the deep sleep longer than 60 s.

Code in `drivers/soc/samsung/exynos9810-sleep.c` (section "int16 unattended sleep test"). The
verdict rule `e9810_plan_verdict()` is in the host-tested `e9810-sleep-pure` block of
`include/soc/samsung/exynos9810-sleep.h`.

- **One step = one suspend that Android starts by itself.**
  - At `PM_SUSPEND_PREPARE` a CLOCK_BOOTTIME_ALARM is armed for the step's time; the alarmtimer
    programs the S-RTC at device suspend.
  - An s2idle step turns the deep request down (the arbiter's `user` veto). Step 2 is a normal deep
    request.
  - At `PM_POST_SUSPEND` one line per attempt gives:
    - the platform outcome deltas (s2idle/slept/early/aborted/refused);
    - the time timekeeping was suspended (BOOTTIME − MONOTONIC growth);
    - the return relative to the alarm;
    - the first wake IRQ (`pm_wakeup_irq()`, its action name);
    - for deep, the CL0 watchdog state at `.enter` (now kept in the cycle record).
- **Verdict:**
  - **RETRY**, not counted when there was no platform cycle at all: merged cycles, a different
    mode, a deep outcome other than slept, or woken more than 2 s before the alarm.
  - **FAIL:** back more than 10 s after the alarm, so the alarm did not wake the system.
  - **INCONCLUSIVE:**
    - suspended more than 5 s short of the plan;
    - the wake IRQ is not `s2mps18-irq`;
    - deep without the watchdog armed for less than the sleep.
  - **PASS** otherwise.
- **Steps and summary:**
  - three counted attempts per step, then the next step; a FAIL or INCONCLUSIVE also ends the step;
  - the summary `trial plan: done: verdict=...` is printed when done and again at every later
    suspend, so the pstore console (`first-return-pmsg.bin`) keeps it.
- **The third sleep** (deep, plan done) is ended by PID1's deadline alarm (build-47, 420 s), whose
  deadline evidence verdict is the existing one.

**Timeline:**

| Phase | Time |
|---|---|
| `boot_completed` | ~90-120 s |
| screen off | +5 s |
| step 1 (s2idle 15 s) | to ~145 s |
| step 2 (deep 15 s) | to ~165 s |
| deep, PID1 deadline alarm | 420 s |
| restart into Lineage | after 420 s |

The steps fit if the screen goes off by ~350 s (earlier when steps retry). A later screen-off
leaves step 2 to the deadline: `not-run`, INCONCLUSIVE.

### 9.3 Tests, DTB, pack

- **Host tests:**
  - `tools/testing/crownlte/sleepu-plan-test.py` builds the real verdict and step machine against
    stubs: 154 checks, 24/24 mutants.
  - `e9810-sleep-test` 142 checks, unchanged.
  - W=1 0 warnings on `exynos9810-sleep.c`, `max77705-ro-battery.c` and every user of the header.
  - Full int16 suite at `6f8054904`: see section 6, plus `sleepu-plan-test` and `sucheck`.
- **DT:** `exynos9810-crownlte-trial-sleepu.dtsi`; `romram-v23a-int16-sleepu.dts` is the int14 r6
  rtc-deep trial plus that dtsi.
  - `/mnt/ssd/int16-tools/sucheck.py`:
    - the daily DTB from this tree is int14 r6's (`50db2a14`; at `6f8054904`; from `0158130bf` it is
      `40b0a143`, section 10);
    - no daily or other trial DTB has a trial switch;
    - int16-sleepu (`e32b147d...`) is the r6 rtc-deep trial (rebuilt byte-identical, `bf18842a`)
      plus exactly the three properties.
  - dt-bus-check 0.
- **Build:** Image `6ad02f3f244e8661912291248c3daafe7c71e8680a7cedab9356012de9962dec`, rc 0, 0
  warnings, re-make compiles nothing, config unchanged.
- **Pack** `pack-romram-int16-sleepu`:
  - ramdisk build-47 `ef1fec47...` (SLEEP_OK, ADB root, 420 s);
  - recovery.img `b8be44711aab8413a3bcb6e7b106d50d1b60513006075075a6ba44f0f142bb1f`,
    68,149,248 bytes;
  - PC copy: `trial-romram-20261104\int16-sleepu\`, with PROVENANCE.txt and SHA256SUMS.

The G-POWEROFF packs of section 6 stay as built from `f0f2e7700`. This Image differs from theirs
only by the switches, which are off without the trial DTB.

## 10. firmware_class.path=/vendor/firmware (daily and int16 trials; ROM-RAM build-60)

**Finding (int16-sleepu-r2, 2026-11-19).** Android tried to suspend four times (114, 204, 295,
385 s). Every attempt aborted 3-6 ms into freezing user space: `Freezing user space processes
aborted ... Abort: Last active Wakeup Source: eventpoll`; suspend_stats `fail=4`, errno -16, step
freeze, `success=0`. Right after each `PM: suspend entry (s2idle)` the firmware cache
(`fw_pm_notify()` on PM_SUSPEND_PREPARE -> `device_cache_fw_images()`) requested the Wi-Fi firmware
again (`nvram.txt_r02b_b2`, `bcmdhd_sta.bin_b2`, `bcmdhd_clm.blob`):
- the direct load failed with -2;
- the request fell back to the sysfs user helper, and ueventd served it from /vendor/firmware;
- the uevent woke an EPOLLWAKEUP listener (healthd's uevent socket in AOSP HealthLoop), so
  `pm_wakeup_pending()` aborted the freeze.

At boot the Wi-Fi driver (`pcieh 0000:01:00.0`) and the abox audio firmware also went through the
fallback. **This is a daily bug too:** 4.9 carries `firmware_class.path=/vendor/firmware` in its DT
`/chosen/bootargs` (sboot appends its own arguments to them; `/proc/cmdline` on 4.9 shows it). 6.12
had no such parameter.

**Where the 6.12 bootargs come from.** Only from DT `/chosen/bootargs`. The trial shim passes them
unchanged: the r2 cmdline was exactly the DTB's `panic=30 ro sched_verbose no_console_suspend`.
- **Daily** (`exynos9810-crownlte-int14`): `panic=30 ro sched_verbose`, from the int10/perf chain.
- **Trials:** `panic=30 ro sched_verbose no_console_suspend`, from `romram-v23a-int12.dts`.

**Change (`0158130bf`, DT only; the Image is unchanged):**
- daily: `panic=30 ro sched_verbose firmware_class.path=/vendor/firmware`, inline at the end of
  `exynos9810-crownlte-int14.dts`;
- int16 trials `romram-v23a-int16-{sleepu,chg,gates,poweroff}`: they include
  `exynos9810-crownlte-int16-fw-path.dtsi`, which sets `panic=30 ro sched_verbose no_console_suspend
  firmware_class.path=/vendor/firmware`.

| DTB | before (`6f8054904`) | from `0158130bf` |
|---|---|---|
| `exynos9810-crownlte-int14` (daily) | `50db2a14` (int14 r6's) | `40b0a1432365ae9a797255d87f365f51d0a02cdf98ce9f4a11a67aabac2dcc23` |
| `romram-v23a-int16-sleepu` | `e32b147d` | `5d2f63d931f0ffce20a097ed0215ccc27deedee4d71a9b77bbc9f2f8b44c4718` |
| `romram-v23a-int16-chg` | `831ba1f6` | `7a1341a2470fa29a613db15a7b7dcf0d6c672387d20bcbe8368477d815f4fd9c` |
| `romram-v23a-int16-gates` | `5ad00b31` | `e4a185d515611d0c68e15994a27712f3f438c0f8c96fd09e2cb0c4496d9bdbab` |
| `romram-v23a-int16-poweroff` | `97c4f96c` | `0648f88eea21020371498b2222a22f006109d2049c54dda0ecbeaf341e883e5e` |

`/mnt/ssd/int16-tools/fwcheck.py` (phandle-aware, like i14check) and a decompiled diff of each pair
show:
- the only difference is `/chosen/bootargs`, extended by exactly
  ` firmware_class.path=/vendor/firmware`;
- `/model` is unchanged;
- there is no trial switch in the daily;
- the old hashes are the references above;
- dtc warnings are unchanged (33 each).
**PASS.** The int16-{poweroff,chg,gates} packs of section 6 were built before this change and keep
their old DTBs. Their build-41 ramdisk masks suspend, so the firmware cache never runs there.

**Where the kernel looks.** `fw_get_filesystem_firmware()` tries each `firmware_class.path` entry,
then `/lib/firmware*`, through `kernel_read_file_from_path_initns()`:
- it opens the path relative to **init_task's fs root** (`get_fs_root(init_task.fs)`);
- it uses kernel credentials (`_request_firmware()` overrides them with
  `prepare_kernel_cred(&init_task)`);
- `kernel_init` is started with `CLONE_FS`, so PID1 shares init_task's fs_struct.

On a real boot, Android's first-stage init switches root (MS_MOVE + chroot) in PID1. That moves
init_task's root too, so `/vendor/firmware` resolves as on 4.9.

In the ROM-in-RAM vehicle, PID1 never chroots or unshares, so the root is the initramfs. Lineage runs
in a container (CLONE_NEWNS, no CLONE_FS) whose VENDOR mount exists only in its own mount namespace.
For the kernel, `/vendor/firmware` names nothing there.

**ROM-RAM build-60** (romram-adb-audio-pid1-sleep `200c4f6`, SLEEP_OK ramdisks only): right after
the container clone, PID1 writes `/vendor/firmware,/proc/<pid>/root/vendor/firmware` (pid = the
container's outer pid) to `/sys/module/firmware_class/parameters/path`. It reads the value back and
logs `firmware_class.path := ... errno=0; reads ...: match`.
- **How the second entry resolves:** in PID1's /proc; the magic link enters the container's root,
  where ueventd served the files from. PID1 already reads container files this way.
- **Access:** the kernel credentials pass the link's ptrace-read check. Yama restricts only attach,
  and ROM-RAM runs SELinux permissive.
- **Why not a bind mount:** a read-only bind of the firmware directory into PID1's namespace was not
  chosen. VENDOR exists only in the container's private namespace, so it would need
  `open_tree(OPEN_TREE_CLONE)` plus fd passing or setns and `move_mount`, or a second VENDOR mount by
  PID1, which "PID1 never opens a block device" forbids.
- **Tests:** host-tested with a model of the kernel's parameter set/get (romram-sleep-evidence-test,
  674 checks).

**Pack `int16-sleepu-r3`:**
- recovery.img `14e90fe04f34c6e09e53f1f18fd3f8f99d71c44553229806b2df0bafca297c7e`, 68,149,248 bytes;
- it is r2 with the DTB `5d2f63d9` and ramdisk build-60 `2ff23fe1`;
- Image `6ad02f3f`, shim `bbea9590`, parent `a8198be0` and restore `8763860c` are unchanged;
- the unpack-verify and a shim rebuild show that only the DTB and the ramdisk differ;
- PC copy: `trial-romram-20261104\int16-sleepu-r3\`.

**r2 must not be run** (it cannot suspend). The RUN-SHEET int16-sleepu section has the r3 run and a
grep that the fix held: PID1's line, no fallback after `PM: suspend entry`, and `suspend_success > 0`
with the plan lines present.

**Also seen in r2, not a suspend blocker:**
- **What it is:** `read descriptors` plus the vendor `sys.usb.config=adb && sys.usb.ffs.ready=1`
  action about once a second for the whole boot (365 times, 14-397 s).
- **Why:** Lineage's adbd (pid 375) finds `/dev/usb-ffs/adb/ep0` (the vendor usb.rc mounts
  functionfs), takes its USB path, and gets no FUNCTIONFS_BIND within 1 s, because PID1's ACM+NCM
  gadget owns the UDC. So it reopens ep0 and writes its descriptors again (`timed out while waiting
  for FUNCTIONFS_BIND, trying again`). adb itself runs over NCM/TCP.
- **Effect:** f_fs raises no uevent and holds no wakeup source, and adbd is frozen like any task
  during a suspend.
- **Not fixed here:** taking away the functionfs mount would stop adbd's USB path, but also the
  `sys.usb.state=adb` the ffs-ready action sets. UsbDeviceManager could then cycle `sys.usb.config`
  and restart adbd, the TCP adb the unattended run's screen-off helper needs. That needs a phone check
  first.

## 11. int16-sleepu-r4: UFS SYNCHRONIZE CACHE, trial wakeup-source names

**Finding (int16-sleepu-r3, 2026-11-19).** The firmware fix of section 10 held: no fallback in the
three suspend windows, and freezing completed in 0.011-0.014 s. All three attempts then failed in
device suspend, the same way each time:
- **UFS:** sd's suspend sends SYNCHRONIZE CACHE(10), because the UFS LU reports its write cache on.
  The read-only guard rejected opcode 35 with DATA_PROTECT (four times, with sd's retries).
  `sd_sync_cache()` forgives only ASC 0x20, 0x3a and 0x74/0x71, so `scsi_bus_suspend` returned -5
  (`last_failed_dev=0:0:0:0`, step suspend).
- **NETLINK:** `PM: Pending Wakeup Sources: NETLINK` appeared about 10 ms after dwc3's `crownlte
  system suspend entry` (cable in, gadget configured). An EPOLLWAKEUP listener on a netlink socket got
  a message; the name says neither which process nor which protocol.

**UFS guard (`970a82adb`).** SYNCHRONIZE CACHE(10) 0x35 and (16) 0x91 are completed locally with GOOD.
They are never sent: a flush makes the device write.
- **Match:** only exactly sd's form (`sd_sync_cache()`, `sd_setup_flush_cmnd()`): every byte after the
  opcode 0 (whole medium, no IMMED, group 0, control 0), and no data. Any other form stays rejected.
- **Why GOOD is right:** under the guard no host write ever reached the device, so its cache holds no
  host data to flush.
- **Code:** `ufshcd_read_only_local_good()` sits in `ufshcd-readonly.h` next to the pass table, and
  `ufshcd_queuecommand()` checks it first, inside the unchanged gate.
- **Log line** (rate-limited, with a running count): `diagnostic completes SCSI opcode 35 locally
  with GOOD, not sent to the device (no host write reached it: nothing to flush) #N`. The count is
  global: it identifies neither the suspend attempt nor the LUN.
- **Scope (Sol r4 R1-S6):** the match is on the CDB, not on the caller. Besides sd's suspend and
  shutdown syncs, it also completes exact block-layer flushes (REQ_OP_FLUSH, built by
  `sd_setup_flush_cmnd()` in the same all-zero form) and passthrough commands (SG_IO) with exactly
  that CDB and no data. All of them are equally safe here, for the same reason.
- **Must stay tied to the write-forbidden policy:** GOOD without a flush is only right while no host
  write can reach the device. A later write-enable stage (`ufs-write-plan.md`, LBA allowlist) must
  send SYNCHRONIZE CACHE to the device again (its plan already lists it as a LUN0 write-path
  command); the local completion must never apply where writes are allowed.

| Policy | Opcodes (control byte 0, no data-out) |
|---|---|
| sent (unchanged) | 00, 03, 08, 12, 1a (6 bytes); 25, 28, 5a (10); a0, a8 (12); 88, 9e/10 (16); 1b with byte4 01 or 10 (byte1 0/1); 1b POWERDOWN (30) only through the system-PM exception |
| completed locally with GOOD (new) | 35 (10 bytes), 91 (16 bytes), all bytes after the opcode 0, no data |
| rejected, DATA_PROTECT (unchanged) | everything else: other SYNCHRONIZE CACHE forms, every write, UNMAP, WRITE SAME, FORMAT, WRITE BUFFER, SECURITY PROTOCOL, MODE SELECT, 1b STOP/SLEEP/LOEJ outside system PM |

- **Gating** is unchanged: `CONFIG_SCSI_UFS_CROWNLTE_DIAGNOSTIC_RO=y` plus DT
  `crownlte,read-only-diagnostic`. Every current crownlte DTB has that property, the daily int14 DTB
  too, because 6.12 still runs storage read-only (`ufs-write-plan.md`). So the change applies exactly
  where the guard applies; without the property commands reach the device unchanged.
- **Suspend path, read from the code:**
  - sd sends only SYNCHRONIZE CACHE. UFS sets no `manage_*_start_stop`, so there is no START STOP.
  - The device W-LU suspend sends SSU POWERDOWN `{1b 00 00 00 30 00}`. The system-PM exception passes
    it (`crownlte_sys_pm` is set at `.prepare`, `pm_op_in_progress` during the W-LU suspend;
    spm_lvl 5, link off).
  - Resume with the link off does a full reset and restore (`ufshcd_reset_and_restore()`). SSU ACTIVE
    (10) follows only if the device is not already active afterwards
    (`if (!ufshcd_is_ufs_dev_active(hba))` in `__ufshcd_wl_resume()`); when it is sent, the table
    passes it.
  - sd runtime PM stays forbidden: there is no `UFSHCD_CAP_RPM_AUTOSUSPEND`, so `rpm_autosuspend` is 0.
    Nothing changes outside system suspend and shutdown (`sd_shutdown()` syncs too).
- **Never run on hardware:** this device suspend and resume path.
- **Host test** `tools/testing/crownlte/ufs-ro-guard-test.sh`: 3,101,876 checks, 0 failures. It
  covers every opcode at lengths 1-16, the 1b and 9e rules, every single-bit change of the two local
  forms, and 3 M random CDBs. 7/7 mutants killed.

**Trial wakeup-source names (`0e751c999`; TEST-ONLY).**
- **Build and gate:** `CONFIG_CROWNLTE_TRIAL_WAKEUP_NAMES` (one line in `crownlte-int14.config`). It
  acts only with DT `/chosen crownlte,trial-wakeup-names`
  (`exynos9810-crownlte-trial-wakeup-names.dtsi`), which only `romram-v23a-int16-sleepu` includes.
  The daily and the other int16 trial DTBs rebuilt at `0e751c999` are byte-identical to section 10's.
- **Names:** right after the Android vendor hook in `ep_create_wakeup_source()` (64-byte buffer),
  sources are named after the task that calls `epoll_ctl()`:
  - `eventpoll:<comm>:<tgid>[/<global tgid>]` for an epoll set's own source;
  - `<dentry>[-<netlink protocol>]:<comm>:<tgid>[/<global tgid>]` per item, e.g.
    `NETLINK-15:healthd:412/1735` (15 = NETLINK_KOBJECT_UEVENT, 0 = NETLINK_ROUTE).
  The tgid is the one the task sees (logcat, Android init); `/<global>` is added only when it differs.
- **Netlink log:** `net/netlink/af_netlink.c` logs each delivery to a netlink socket while a suspend
  runs its device phases (`pm_suspend_target_state` set; at most 32 lines per 5 s). Each line gives
  the receiving protocol and portid, the sender, and the content: a uevent's `action@devpath`, or the
  nlmsg type plus interface, flags and change for RTM_NEWLINK/RTM_DELLINK.
- **Not silenced:** r4 is the diagnostic run for NETLINK.
- **Host test** `wakeup-names-test.sh`: 255 checks; 5/5 mutants killed.

**Build:** Image `4357fabd556638a7267eefb2113cde42e8cea802466c7f962c17ab289434e1e8` (33,677,320
bytes), config `31502178` = `crownlte-int14.config`.
- `make` rc 0 with 0 warnings, and a re-make compiles nothing.
- W=1 on `ufshcd.c`, `eventpoll.c` and `af_netlink.c` adds no warning (only the two upstream
  kerneldoc warnings of `ep_get_upwards_depth_proc`).

DTB `romram-v23a-int16-sleepu`
`09d59e45e192a3a19785983a8973ef1400df29e8f57883511118f551697c605e` = section 10's `5d2f63d9` + that one
property (`int16-tools/r4check.py` PASS).

**Pack `int16-sleepu-r4`:**
- recovery.img `492003cf4892b7092c76ae58ea278fee9428cb73908c12ecfc2dbdf5aceee9c1`, 68,149,248 bytes;
- it is r3 with the new Image and DTB; ramdisk build-60, shim `bbea9590`, parent `a8198be0` and
  restore `8763860c` are unchanged;
- unpack-verify: outside the blobs the loaders differ only in the build date, and a shim rebuild
  reproduces both loaders;
- PC copy: `trial-romram-20261104\int16-sleepu-r4\`.

**r3 must not be run any more.** The RUN-SHEET int16-sleepu section has the greps:
- the local-completion line;
- no `scsi_bus_suspend returns`;
- no UFS error after the first suspend;
- the full `Pending Wakeup Sources:` and `Last active Wakeup Source:` names, and the netlink lines.

## 12. int16-sleepu-r5: Sol 6.2 R1 on r4

Sol 6.2 R1 on r4 (`970a82adb`, `0e751c999`, `c8ed5a9e3`, RUN-SHEET `662aae6`): CHANGES REQUIRED. It
judged the UFS local completion sound. The fixes:
- **S1 (blocker), `246f3245e`:** `pm_wakeup_pending()` passed the abort text, which holds
  wakeup-source names (with the trial names a task's comm), as the format of
  `log_suspend_abort_reason()`. It is now `log_suspend_abort_reason("%s", ...)`.
  - A grep of the tree found no other path from a wakeup-source name to a format: the summary
    builders, `wakeup_reason.c`'s output, sysfs, trace events and the trial lines all use `"%s"`.
  - `log_suspend_abort_reason()` and `log_abnormal_wakeup_reason()` now carry `__printf(1, 2)`; the
    full build has 0 warnings.
  - Trial names and logged interface names and uevent text also map `%` to `_`.
- **S2, S4, `ff8c163fa`:** the trial netlink log:
  - checks its rate limit before looking at any payload;
  - shows a uevent's `action@devpath` only for kernel uevents (`alloc_uevent_skb()` sets portid 0,
    which a user-space sender cannot have) and metadata otherwise;
  - reads IFLA_IFNAME from the message with bounds checks (`crownlte_trial_nl_ifname()`, host-tested
    under ASan) instead of an ifindex lookup that loses unlisted devices or uses the wrong netns;
  - prints with `printk_deferred()`.
- **S3, `007758178`:** with the trial diagnostic on, ufshcd logs the W-LU system suspend and resume
  (result, device power mode, link state) and the first READ that completes GOOD after a successful
  resume. The RUN-SHEET UFS verdict needs all three: a per-window check on one deduplicated kernel
  stream, separate from the sleep verdict.
- **S5, `246f3245e`:** at an abort the trial diagnostic prints every active source on its own line;
  the summary is cut at 256 bytes.
- **S6:** the RUN-SHEET has the hang steps, and section 11 above now has the conditional SSU ACTIVE
  and the scope of the local completion.

**Image** `0994ee651cc40e7b586fac406d6e60447dca4584ae7247475ccedb127a1c5227` (33,677,320 bytes,
`007758178`, config unchanged).
- Build rc 0, 0 warnings; a re-make compiles nothing.
- W=1 on the changed files and every `log_*_reason` caller adds no warning. Pre-existing: the ACK
  `wakeup_sources_stats_open` prototype and two eventpoll kerneldoc warnings.
- Host tests: `wakeup-names-test` 21,642 checks (8/10 mutants killed, the 2 survivors equivalent);
  `ufs-ro-guard-test` unchanged.

**DTB:** r4's `09d59e45`, rebuilt byte-identical at `007758178`.

**Pack `int16-sleepu-r5`:**
- recovery.img `bdc4477dfcff5abd5de0d9be91ed62d5e381412d0b5cffcef58a8a3e512f163d`, 68,149,248 bytes;
- it is r4 with only the Image replaced; DTB, ramdisk build-60, shim `bbea9590`, parent `a8198be0` and
  restore `8763860c` are unchanged;
- unpack-verify: outside the blobs the loaders differ only in the build date, and a shim rebuild
  reproduces both loaders;
- PC copy: `trial-romram-20261104\int16-sleepu-r5\`.

**r4 must not be run.**

## 13. int16-sleepu-r6: Sol 6.2 R2 on r5

Sol 6.2 R2 on r5: CHANGES REQUIRED. It verified the `"%s"` fix and the `__printf` annotations, the
bounded IFLA_IFNAME parser, the rate-limit placement, the deferred netlink log and the unchanged local
SYNCHRONIZE CACHE completion. The fixes:
- **S7, `076213954`:** portid 0 does not prove that the kernel generated a uevent: the privileged
  relay (`uevent_net_rcv_skb()` -> `uevent_net_broadcast()`) broadcasts a user payload with portid 0.
  - `alloc_uevent_skb()` now sets `NETLINK_SKB_CROWNLTE_KUEVENT` (0x40, a kernel-internal value in
    `enum netlink_skb_flags`) in `NETLINK_CB(skb).flags`, and the relay clears it on its copy.
  - User sends never carry the bit (`netlink_sendmsg()` assigns flags from scratch). Clones and
    cross-netns delivery keep the control block.
  - The trial log shows `action@devpath` only with the mark. The relay's wire-visible portid is
    unchanged.
- **S10-S13, `aa2928092`:**
  - **S10:** the per-source abort lines and the first-read line use `printk_deferred()`. They can run
    with IRQs off or in the UFS completion IRQ, where a synchronous legacy console must not flush.
  - **S11:** the read marker needs a transfer (`scsi_bufflen() - scsi_get_resid() > 0`), and the line
    reports `<done> of <bufflen> bytes`.
  - **S12:** the trial static key is exported, and the completion path tests it before the atomic,
    so with the DT property absent the completion path costs only a patched-out branch.
  - **S13:** `%` and non-printing bytes are filtered from the dentry-derived base of trial names too.
- **S14:** the abort lines are described (code comment and RUN-SHEET) as a snapshot for
  counter-triggered aborts.
- **S8, S9 (RUN-SHEET `7f47c8a`):** the UFS window check:
  - keeps continuation records (on the r3 log the old filter made 40 of 45 sequence gaps);
  - anchors the window boundaries to the start of the record text;
  - needs a continuous sequence from the entry through the qualifying read;
  - treats a final window without its exit as cut only with restart evidence after its entry;
  - after the exit, counts only UFS data-I/O failures, and only while no read has been seen.

  Re-validated: r3 -> `UFS verdict: FAIL` (windows 1-3); r2 -> 4x not reached, `INCONCLUSIVE`; 14
  synthetic logs as expected.

**Image** `c3b36390f500ded642822b4f674e71714ca95496dca2fe80c79c84bb78f26b3e` (33,677,320 bytes,
`aa2928092`, config unchanged).
- Build rc 0. The warnings are only the known 73 vendor bcmdhd ones: the `netlink.h` change
  recompiles most of the tree.
- A re-make compiles nothing.
- W=1 on the changed files adds no warning.
- `wakeup-names-test`: 21,645 checks (9/11 mutants killed, the 2 survivors equivalent).

**DTB:** r4's `09d59e45`, rebuilt byte-identical at `aa2928092`.

**Pack `int16-sleepu-r6`:**
- recovery.img `a12cdbc271d0d15cd24f90eb9da8ba43d063712ab2be45109c5affd412abfea3`, 68,149,248 bytes;
- it is r5 with only the Image replaced; DTB, ramdisk build-60, shim `bbea9590`, parent `a8198be0` and
  restore `8763860c` are unchanged;
- unpack-verify: outside the blobs the loaders differ only in the build date, and a shim rebuild
  reproduces both loaders;
- PC copy: `trial-romram-20261104\int16-sleepu-r6\`.

**r5 must not be run.**

## 14. int16-sleepu-r7: Sol 6.2 R3 on r6 (last round for the trial diagnostics)

Sol 6.2 R3 on r6: CHANGES REQUIRED, small. It reproduced the r2/r3 verdicts on 18 synthetic streams and
verified S7 and S11-S14 in source. This is the owner's last review round for these trial-only
diagnostics, so the fixes simplify rather than add.
- **S15, `84cdfb40d`:** on the trial path (static key on) the `Pending Wakeup Sources:` summary in
  `pm_wakeup_pending()` now goes out with `printk_deferred()` (same text, `PM: PM: ...`). A synchronous
  `pr_info()` there flushed the deferred per-source lines through the legacy console with IRQs off.
  The daily path keeps the `pr_info()`.
- **S16-S18 (RUN-SHEET):** the UFS window check is simplified.
  - FAIL only on a failure seen directly inside an entry-exit window.
  - PASS only with both W-LU done lines in the window, the first-read GOOD line before the next entry,
    and no gap.
  - Everything else is INCONCLUSIVE, with the lines listed for a human. The post-exit inference is
    gone.
  - A later `independent timer restart returned` clears the "ended by the deadline restart" mark.

**Image** `fe55716f37f66bb682dc6522a9f02ef91ea7b7aef792575d2df6fa2a53b45e4c` (33,677,320 bytes,
`84cdfb40d`, config unchanged).
- Build rc 0, 0 warnings; a re-make compiles nothing.
- W=1 on `wakeup.c`: only the pre-existing prototype warning.

**DTB:** r4's `09d59e45`.

**Pack `int16-sleepu-r7`:**
- recovery.img `ac2c22950ec2b3d46b3aa610fff8dbd2a22f85797e55bc0f52dfa23c54f60c46`, 68,149,248 bytes;
- it is r6 with only the Image replaced; DTB, ramdisk build-60, shim `bbea9590`, parent `a8198be0` and
  restore `8763860c` are unchanged;
- unpack-verify and a shim rebuild: only the Image and the build date differ;
- PC copy: `trial-romram-20261104\int16-sleepu-r7\`.

**r6 must not be run.**

## 15. int16-sleepu-r8: the USB state uevent and the S2MPS18 interrupt (r7 on hardware)

The r7 run (2026-11-19) was clean (RECOVERY restored, no oops), and the r4/r5 diagnostics named two
blockers.

**1. USB state uevent during the suspend (`7e83376e4`; daily code).** All four attempts, s2idle and
deep, aborted about 9 ms after dwc3's `crownlte system suspend entry` (cable in, gadget configured).
- **Evidence:** the trial log showed a kernel uevent
  `change@/devices/virtual/android_usb/android0` delivered to portids 326 582 504 425 331 318 296 84 5,
  and the abort `NETLINK-15:android.hardwar:318/588`. Pid 318 is `vendor.health-samsung` (the health
  HAL, whose HealthLoop uevent socket uses EPOLLWAKEUP).
- **Chain:**
  - `dwc3_gadget_suspend()` -> `dwc3_disconnect_gadget()` -> `__composite_disconnect()` ->
    `android_set_disconnected()` (and `reset_config()` -> `android_set_unconfigured()`);
  - ACK `android_configfs_uevent.c` then schedules its work on `system_wq`, which is not freezable;
  - `android_work()` sends `USB_STATE=DISCONNECTED` in the device phase.
- **4.9:** `dwc3_otg_start_gadget(on)` holds the `dwc3-otg` wakelock while the gadget is on, so 4.9
  never suspends with a USB host attached.
- **Fix:** the work goes on `system_freezable_wq`. It waits until the thaw after resume and then reports
  the state as it is: CONFIGURED again after the host re-enumerates, DISCONNECTED if the cable went.
- **event_count:** 200 / 213 / 221 / 231 at the four aborts (about 0.11/s), cumulative over all
  uevents on that socket. It is not driven by the adbd FunctionFS retry loop, which sends no uevent.
- **Daily:** the daily holds `max77705-chg-wdt` while charging, so on a PC cable it normally does not
  suspend (like 4.9). When it does with the gadget connected, the state uevent now follows the resume
  instead of aborting it.

**2. S2MPS18 interrupt never armed (`4b3f5832a`; S-RTC code).** Every sleepu run logged
`IRQ mask TOP[0x02] <= 0xff failed (-5, read back 0x07)` and `IRQ mask PMIC[0x0c] <= 0xff failed (-5,
read back 0x7f)`, then `PMIC IRQ not armed` and `alarm IRQ NOT wired`.
- **Cause:** TOP 0x02 is INTSRC_MASK (bits 2..0 exist) and PMIC 0x0c is INT6M (bits 6..0). The -5 was
  the driver's own full-byte compare. 4.9 never reads these back, and sets INTSRC_MASK =
  read-back & ~PMIC = 0x06, the value 6.12 finds at probe.
- **Fix:** `s2mps18_irqmask_readback_ok()` (`include/linux/mfd/samsung/s2mps18-irqmask.h`) compares
  the implemented bits only (0x07, 0x7f, else 0xff), and unimplemented bits must read 0.
- **Unchanged:** the writes and the ACPM write policy.
- **Write sequence:**
  - TOP 0x02 <= 0xff (reads 0x07);
  - PMIC 0x07..0x0d <= 0xff (0x0c reads 0x7f);
  - INT1..INT7 cleared by reading them;
  - the handler requested;
  - PMIC 0x08 <= 0xfb;
  - TOP 0x02 <= 0xfe (reads 0x06).
- **Host test:** 30 checks; 4/4 mutants killed.
- **Daily:** the daily DTB keeps S-RTC closed and never runs this code.

**3. Trial plan RTC line (`11b34e838`).** The plan's boot line is printed before the RTC registers. At
its first step the plan now logs `trial plan: wake alarm RTC present (step N)` (or NOT present).

**Image** `f143e80853891af52d0300c459f439d9b63b931764d281ed01b68495e2bc1597` (`11b34e838`).
- Build rc 0, 0 warnings, and a re-make compiles nothing.
- W=1: only the pre-existing ACK prototype warnings in `android_configfs_uevent.c`.
- `sleepu-plan-test` PASS (a `pr_warn` stub added); `e9810-sleep-test` 142 checks.

**DTB:** r4's `09d59e45`. **Ramdisk:** build-60.

**Pack `int16-sleepu-r8`:**
- recovery.img `ee22198257b3359dcc4ca1338450e0b6d9c55063fc700e4d22c2cae089ba2189`, 68,149,248 bytes;
- unpack-verify and a shim rebuild: only the Image and the build date differ from r7.

**r7 must not be run.**

## 16. int16-sleepu-r9: Sol 6.2 R1 on r8, and the 4.9 USB host-session hold

Sol 6.2 R1 on r8 confirmed the approach and asked for:
- **S1 (daily), `959724576`:** with the USB state work deferred past the freeze, a host that sends
  GET_DESCRIPTOR on resume and then stalls left user space at CONFIGURED.
  - `android_uevent_plan()` (pure, `android_configfs_uevent_state.h`) also tracks the last reported
    CONFIGURED state and sends what makes user space match the snapshot (CONFIGURED -> CONNECTED now
    sends CONNECTED).
  - Exhaustive host test: every sequence of up to 8 operations (6,725,600) with the freeze, 0
    violations. The pre-r9 logic fails the Sol interleaving.
- **S2, S3:** trial lines for every USB state uevent sent (`during system suspend: yes|no`) and for
  the PMIC suspend callback's successful wake arm. The run sheet judges them per suspend window.
- **S4, `1695000d0`:** `device_init_wakeup()` checked. A parent failure undoes the arm; a child failure
  keeps time reads without wired alarms.

**The 4.9 USB host-session hold (owner decision, daily), `8b6681455`.**
- **4.9:** `drivers/usb/dwc3/otg.c:369` `dwc3_otg_start_gadget(on)` takes the `dwc3-otg` wakelock and
  `:414` releases it when the gadget is turned off. The gadget is on for a USB host port, from attach
  to detach:
  - `usb_notifier.c:443-452`: MUIC USB/CDP -> `NOTIFY_EVENT_VBUS` -> `dwc3_exynos_vbus_event()` ->
    `b_sess_vld` -> the `otg.c:67-78` state machine;
  - it is turned off for chargers (`usb_typec_manager_notifier.c` `cable_type_check()`, MUIC TA).
- **6.12:** dwc3 does not learn of an unplug from VBUS, so the MUIC path poll decides from BC_STATUS,
  every 2 s running, at most 5 s idle, and at once after a resume. `e9810_usb_host_session()`: VBUS and
  CDP, or SDP without a data-contact-detect timeout. While it holds, the wakeup source
  `max77705-usb-host` is held, with one line per change. It is released when the session goes, and
  at remove or shutdown.
- **Trial bypass:** the existing `samsung,trial-deep-on-usb-host` (the trial accepts sleeping with the
  PC host attached and the link dropping) means no source is registered, with a TRIAL ONLY line.
- **Difference to 4.9:** no "no enumeration within N s -> charger" step. While charging,
  `max77705-chg-wdt` holds anyway.
- **Daily impact:** on a PC data cable the daily does not suspend until the cable is pulled, as on 4.9.
  On a wall charger (DCP) nothing changes.

**Image** `592dad41bdbdbf9010973ff9d5c7da2dffa4c760fcc41a11c1f43a21e6ce950f` (`1695000d0`).
- Build rc 0, 0 warnings.
- `e9810-sleep-test` 407 checks, `android-uevent-test` exhaustive, `sleepu-plan-test` PASS,
  `s2mps18-irqmask-test` 30 checks.

**DTB:** r4's `09d59e45`.

**Pack `int16-sleepu-r9`:**
- recovery.img `a526d61820045f6d222baa1854eb32573577b3fca337008d85a812ad52c3fc35`;
- only the Image differs from r8 (unpack-verify and shim rebuild).

**r8 must not be run.**

## 17. int16-sleepu-r10: Sol 6.2 R2 on r9, and the owner's design for the USB host-session hold

**The USB host-session hold (owner design, daily), `8285a3a40` + `75067e5ae`.** It replaces r9's
poll-only predicate (Sol R2 S7, S8: a BC_STATUS class alone cannot tell a host from a charger that
looks like one, or a host that never enumerates). The hold is now taken on real host activity, and the
poll only releases it. The state machine is pure, in `include/soc/samsung/exynos9810-usb-host-hold.h`,
and runs under the irq-safe `s9p_host_lock`. TAKE and RELEASE map to `__pm_stay_awake()` and
`__pm_relax()` of `max77705-usb-host`, with one rate-limited line each.
- **Take:** the gadget reports host activity. `__android_set_connected()`
  (`android_configfs_uevent.c`), called from `composite_setup()` for every control request, calls
  `exynos9810_max77705_usb_host_activity(true)`. The hold is taken when the last BC_STATUS read shows
  VBUS and no charger class. With no usable read yet, the poll is kicked at once, and its read takes
  the hold. 4.9 records the same point, the first setup / the CONNECTED transition, in
  `drivers/usb/gadget/configfs.c:1715-1724` (`set_usb_enumeration_state()`).
- **Never for a charger class** (4.9 `drivers/muic/max77705-muic.c:1595-1612`): CHGTYP DCP, or
  PRCHGTYP 1-5 (Samsung 2 A, Apple 0.5/1/2 A, 12 W; UNOFFICIAL_CHARGER on 4.9 even with USB/CDP).
  Such a charger never sends a setup anyway, nor does a powered port with no data or a PC that is off.
- **Release** happens on any of:
  - the gadget disconnects (`exynos9810_max77705_usb_host_activity(false)`);
  - the poll sees no VBUS or a charger class (the session is over; the activity is forgotten);
  - 5 failed BC_STATUS reads in a row (`E9810_HOLD_FAIL_MAX`; a stale hold is bounded, with a line);
  - the poll is off: `poll_ms` 0, or stopped at remove/shutdown (`s9p_host_m` is cleared first).
- **`poll_ms`** is a `module_param_cb` (Sol R2 S11). Writing it re-arms the bound instance at once:
  0 releases the hold, and a later value > 0 restarts the poll, whose next read takes the hold again
  if the host session is still there.
- **Invariant** (host test): held => poll on, the last read valid with VBUS and no charger class, host
  activity since, fewer than 5 failed reads in a row.
- **Trial bypass unchanged:** with `samsung,trial-deep-on-usb-host` the source is never registered.
- **Remaining window: plug-in to the host's first control request.** The phone may suspend in this
  window. It is acceptable because:
  - the window is short: once the gadget's pull-up is on, a USB 2.0 host sends its first
    GET_DESCRIPTOR within about 100-200 ms (attach debounce, then reset);
  - the hold can be delayed, not missed. A suspend in the window drops the link; after the next wake
    the host enumerates again, and its first setup takes the hold;
  - 4.9 also took its wakelock asynchronously, in the OTG state machine's work after the VBUS
    notifier (`otg.c:67-78` -> `:369`), so it too had a window from the attach (a shorter one);
  - taking the hold on activity is what keeps chargers, power-only cables and a PC that is off from
    holding the phone awake. A take at VBUS time cannot tell them apart.
- **Daily impact:**
  - On a PC that enumerates the phone, the phone stays awake while the session lasts, as on 4.9.
  - Wall chargers, Samsung/Apple chargers, power-only cables and a PC that is off take no hold. That
    is better than r9 and than 4.9's VBUS-based take.
  - `poll_ms=0` no longer leaves a stale hold.

**Sol 6.2 R2 on r9, the other items:**
- **S6 (run sheet):** the USB verdict now FAILs on any `during system suspend: yes` line anywhere
  (serial, logcat copy, pmsg). It is INCONCLUSIVE for:
  - unpaired boundaries;
  - a window that a gap could hide. PID1's suspend_stats count must match the entries seen, and the
    kernel counts every `PM: suspend entry` once in `pm_suspend()`;
  - a capture that does not end with the deadline restart.

  Sol's two cases (a lost window; a `yes` line whose entry was lost) PASS with the r9 check. With the
  r10 check they are INCONCLUSIVE and FAIL. Also checked: 32 synthetic logs (11/11 rule mutants caught), and the r7 and r3 logs.
- **S9 (daily, pre-existing ACK bug), `75067e5ae`:** after SET_CONFIGURATION the android `configured`
  flag follows `cdev->config != NULL`, read under `cdev->lock` (`composite.c`).
- **S10 (daily), `75067e5ae`:** the reported USB state advances only on a successful send
  (`android_uevent_reported()`, per send). A failed send re-runs the work up to `ANDROID_UEV_RETRIES`
  (3) times, then logs and waits for the next change. The exhaustive test found that committing only
  when every send in a run succeeded is wrong (a failed CONNECTED, then a delivered CONFIGURED and a
  racing disconnect).
- **S12 (daily), `10cc953f2`:** when the RTC child's `device_init_wakeup()` fails:
  - `device_init_wakeup(false)`;
  - the alarm callback is unhooked (`devm_release_action()`);
  - `RTC_FEATURE_ALARM` is cleared;
  - time reads and opted-in time writes stay.

  The parent's failure path also calls `device_init_wakeup(false)`.
- **S13 (trial), `10cc953f2`:** the PMIC arm line is numbered (`... for this suspend #N`). Every RTCA0
  interrupt logs `crownlte trial: RTC alarm 0 interrupt after PMIC wake arm #N (wake still
  armed|disarmed, after resume)`, not rate-limited. The run sheet ties the record to the window that
  holds arm #N, wherever the IRQ thread lands. Without that record, the step's s2mps18-irq wake is
  INCONCLUSIVE.

**Tests:**
- `usb-host-hold-test`: 280 checks; every sequence of up to 7 of 11 events (21,435,887) plus 2,000,000
  random sequences, 0 violations; 7/7 mutants killed.
- `android-uevent-test`: 21 checks; exhaustive 5,380,839 sequences plus 2,000,000 random, 0 violations
  (the pre-r9 logic: 276,604 violations); 2/2 new mutants killed.
- `e9810-sleep-test` 142, `sleepu-plan-test` PASS, `s2mps18-irqmask-test` 30.

**Image** `6ce66eca784aa4780c048d1844eadad4822eebdf7657cefab6d16b10029a1d90` (`10cc953f2`).
- Build rc 0; a re-make compiles nothing.
- W=1: only the two pre-existing ACK prototype warnings in `android_configfs_uevent.c`.

**DTB:** r4's `09d59e45`.

**Pack `int16-sleepu-r10`:**
- recovery.img `c6c4bc7cd1a2d806b89faa1fa47b7a05897cd6ce6f1a59d3379dd1864e992e1b`;
- only the Image differs from r9 (unpack-verify and shim rebuild).

**r9 must not be run.**

## 18. int16-sleepu-r11: Sol 6.2 R3 on r10

Sol confirmed:
- the DWC3 setup hook runs in the threaded IRQ path with IRQs off and uses only IRQ-safe locking,
  wakeup and workqueue calls;
- S9 and S12 are correct;
- the daily behaviour is sound.

**S14 (blocker) + S19, owner decision, `c589153ca`:** r10's uevent retry was a use-after-free. Its
path:
1. A work is running when `android_device_destroy()` clears `opts->dev`.
2. `flush_work()` waits for that run.
3. The run fails a send and requeues itself.
4. The requeued work then runs on the gadget that `gadgets_drop()` -> `config_item_put()` frees.

The fix:
- The retry is gone. The reported state still advances only on a successful send. A failure leaves it
  behind, and the work queued by the next state change sends what is missing.
- `android_queue_work()` asserts `opts_lock` and queues only while `opts->dev` is set.
- The teardown clears `opts->dev` under the lock, then calls `cancel_work_sync()`.
- Pre-existing in the ACK code: `device_destroy()` sleeps, so it now runs after the spinlock is
  dropped.

Host test:
- 11,111,110 sequences, with the teardown in the model: 0 violations.
- The r10 logic leaves work after the teardown in 2,818,838 of them.

**S15, `d79490c37`:**
- **Generation-tagged reads.** A BC_STATUS read is split into its start (`e9810_hold_sample()`, which
  returns a generation) and its result (`e9810_hold_poll(h, gen, bc)`). Every setup and every
  disconnect advances the generation, and a result older than that is dropped. A read started before
  an attach, or before any later setup (for example a VBUS dip read racing one), never ends the
  session.
- **A disconnect drops the cached read.** A new cable never takes from the previous cable's read.
- **Read requests survive re-arms.** A read the hold asks for (`kick`: activity that cannot take, or
  the poll turning on) runs at once. `muic_backstop_arm()` keeps delay 0 under the same lock as the
  activity's own kick, so the periodic re-arm no longer pushes it back.
- **DCD-timeout ports are not host sessions.** 4.9 parity: `max77705-muic.c:1596-1600`, SDP with a
  DCD timeout is TIMEOUT_OPEN. This closes the power-only-port swap that dwc3 never reports.
- **Host test:** a physical model (cables, an unplug dwc3 never sees, separate resets and setups,
  reads applied after any event):
  - 183,063,615 sequences, 0 violations;
  - 12/12 mutants killed;
  - the surviving mutants found two things: a stale result needs no read request of its own, and
    every setup, not only the first, must advance the generation.
- **Remaining corner:** a session can be carried over an unseen swap, within one poll period, to
  another port with VBUS and data contact but no host. It lasts until the next unplug or charger
  read.

**S16 + S17 (run sheet, owner decision):**
- After init, any gap of 3 or more records outside the windows makes the USB verdict INCONCLUSIVE.
  The suspend count is printed as a diagnostic only.
- A PASS needs deadline-specific evidence: `reason=deadline` on evidence line 1, `diagnostic deadline
  reached`, nothing contradicting it (another reason, `independent timer event=2` with a reason other
  than 1, `restart returned`).
- An open final window passes only when the serial is gap-free from its entry through those lines.
  The pmsg alone does not count.
- Replays: Sol's three R3 traces each PASS with the r10 check and are INCONCLUSIVE with this one. The
  r7 and r3 logs are INCONCLUSIVE, as before.

**S18, `3606b5f13`:**
- The IRQ thread takes `arm_seq` and the wake state at entry.
- The suspend callback calls `synchronize_irq()` before it numbers a new arm.
- The run sheet rejects a record that appears after a later arm line.

**S20, `d79490c37`:**
- The probe's first arm and the poll_ms setter's instance pointer are published in one
  `s9p_muic_global_lock` section.
- remove and shutdown clear the pointers, turn the hold off, and only then do the rest of the
  teardown; the work is cancelled last.

**Daily impact:**
- No use-after-free at gadget teardown.
- A failed USB_STATE uevent is no longer retried; it is resent at the next USB state change.
- A PC session is no longer lost to a read that races the host's first request.
- A power-only port (DCD timeout) never holds the phone awake, even when swapped in quickly after a PC.
- The suspend callback may wait for a PMIC IRQ handler that is already running.

**Image** `25b316a385f7856f07e6b821508c9ce9a107bea175fc048b0a7369021d751735` (`3606b5f13`).
- Build rc 0; a re-make compiles nothing.
- W=1: only the two pre-existing ACK prototype warnings.
- `e9810-sleep-test` 142, `sleepu-plan-test` PASS, `s2mps18-irqmask-test` 30.

**DTB:** r4's `09d59e45`.

**Pack `int16-sleepu-r11`:**
- recovery.img `9dc200130045b3284d8a25126c0569ea041619dd4e1bd03fb5a40b97e0c4d1de`;
- only the Image differs from r10 (unpack-verify and shim rebuild).

**r10 must not be run.**

## 19. int16-sleepu-r12: Sol 6.2 R4 on r11

Sol: converging, no blockers. Verified: S14/S19 single-gadget ordering, S15/S20 locking and no re-arm
after the halt; all three R3 traces are INCONCLUSIVE.

**S22 (daily), `ee891de08`:** the r11 DCD-timeout veto could deny the hold to a genuine slow host:
1. It enumerates while BC_STATUS still reads 0x85.
2. The first read after its setups clears the activity.
3. A later 0x81 cannot take the hold, because the host sends no more setups once it is on bulk traffic.

4.9 classifies such a port as TIMEOUT_OPEN but keeps the USB path and lets enumeration decide
(`max77705-muic.c:1401`; `usb_typec_manager_notifier.c:342` `cable_type_check()`, `:824`).

The fix:
- `h->dcd_host` overrides a DCD-timeout read when setups have been seen and the previous valid read
  since the last disconnect showed no data contact (none, no VBUS, a charger class, or also a DCD
  timeout).
- A power-only port never sends a setup, so it never holds.
- A read that changes from data contact to a DCD timeout (an attachment dwc3 did not report) still ends
  the session.

Host test:
- New cables: a slow host, and an event that settles its detection to 0x81.
- 435,984,839 sequences, 0 violations; 17/17 mutants killed.
- The model found that a read without VBUS is an attachment boundary, and that clearing the override at
  poll off is redundant (removed).

**S21, `37c1f0754` (pre-existing ACK bug):**
- Every `androidN` device is created with `MKDEV(0, 0)`, so `device_destroy()` could unregister another
  gadget's device. The teardown now calls `device_unregister()` on its own device.
- `android_opts` is cleared only by the gadget that owns it.

**S23, `f37b69ccd`:**
- The arm number is published inside `disable_irq()` / `enable_irq()`.
- A noirq suspend callback records the arm whose noirq phase ran.
- The IRQ thread marks its record `after its noirq suspend` (the wake interrupt) or `before its noirq
  suspend: ambiguous` (an interrupt pending at the arm, replayed at `enable_irq()`, or one during the
  suspend entry). Only the first kind corroborates a wake in the run sheet.

**S24 (run sheet):**
- The deadline evidence must come before `diagnostic deadline reached` in the framed serial.
- Both captures are scanned for any other reason and for every restart return: the child's `restart
  returned`, and PID1's `independent timer event=3` and `independent restart syscall returned`
  (`init.c:847-865`).
- The positive evidence and the open-window tail come only from framed serial.
- Sol's three R4 cases each PASS with the r11 check and are INCONCLUSIVE with r12.
- 43 synthetic logs; 20/20 rule mutants caught.

**Daily impact:**
- A slow PC host whose port first reads a DCD timeout now keeps the phone awake for its session, as on
  4.9.
- Power-only ports still never do.
- Dropping one of two gadgets no longer removes the other's `android_usb` device.
- Each suspend with a wake arm now briefly disables the PMIC interrupt to publish the arm number.

**Image** `e402489f46843cae26294e159bc9c663102bad77c82ff4b00dc6065217462e1e` (`f37b69ccd`).
- Build rc 0; a re-make compiles nothing.
- W=1: only the two pre-existing ACK prototype warnings.
- `android-uevent-test` 25, `e9810-sleep-test` 142, `sleepu-plan-test` PASS, `s2mps18-irqmask-test` 30.

**DTB:** r4's `09d59e45`.

**Pack `int16-sleepu-r12`:**
- recovery.img `0d8e9b9d5a6915cc3dded4f8d57da720d5b5cc6464a02f8703df8d82c7569140`;
- only the Image differs from r11 (unpack-verify and shim rebuild).

**r11 must not be run.**

**Sol 6.2 R5 on r12: APPROVE.** Two nits, no new review round.
- **S26 (run sheet only, romram-src `64e62c9`):** the USB check now also counts PID1's
  `independent timer child reaped` and `independent timer child cannot be waited for` as restart
  returns in both captures. The timer child exits only after `reboot()` returned (`init.c:780`,
  `:872`), so its reap proves the restart failed even when the return records were lost in a gap.
  This applies to the r12 pack as it is; nothing was rebuilt.
- **S25 (kernel, the poll_ms debug path), committed after the pack:**
  - The problem: turning the poll off drops the cached read but keeps the activity. A PC unplugged
    and a power-only port plugged while the poll was off (dwc3 missing the disconnect) could let the
    PC's old setups override the new port's DCD timeout once the poll came back.
  - The fix: the DCD-timeout override (S22) now also needs a setup since the poll was last turned
    on or off (`h->fresh`). Turning the poll on or off clears the override.
  - A DCD-timeout read with only older setups refuses and releases the hold but keeps the activity.
    A still-attached slow host holds again at its next setup or at a read with data contact. A
    power-only port never holds.
  - `e9810_hold_poll_on()` acts on transitions only, as the driver calls it.
  - Host test: 308 checks, 435,984,839 sequences, 0 violations. The model drops the r12 "poll off
    makes it don't-care" exemption and adds the S25 sequences.
  - **Not in the r12 pack.** The trial never writes `poll_ms`, and its trial DTB leaves the hold
    unregistered anyway. The fix ships with the next integration build. `int16-sleepu-r12`
    (recovery `0d8e9b9d`, Image `e402489f`) stays the pack to run. The tree after this commit
    builds Image `403df590...`, which no pack contains.
