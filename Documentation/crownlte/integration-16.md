# crownlte integration 16: chg-49 merged, G-POWEROFF (4.9 power-off)

Branch `crownlte-integration-16` from int15 `9d67c92bb` (fix rounds 1-6 + the Sol R7 S20 doc fix),
worktree `/mnt/ssd/int16` on gekko. Build only; nothing here has run on the phone.

Integration 16 does two things:
- it merges `crownlte-chg-49` `ecf913540` (the charger gates, fix round 6, plus the Sol R7-S4
  comments). This resolves int15 Sol R7 S19;
- it adds **G-POWEROFF**, an owner gate for 4.9's power-off (chg-49 Sol R7 S3). It is armed in
  trial DTBs only.

**The daily DTB stays exactly int14 r6's** (`exynos9810-crownlte-int14`, `50db2a14...`, rebuilt
byte-identical from this tree). Every gate of int15, chg-49 and int16 is armed only in the trial
DTBs (section 5).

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
| `exynos9810-crownlte-int14` (daily) | `50db2a14882c1565...` | int14 r6's, byte-identical; gates G-CHG-RESTART, G-NFC-BL (as r6); no int15/chg-49/int16 gate or self-test |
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
