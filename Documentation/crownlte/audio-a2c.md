# crownlte 6.12: audio stage A2c, pd-aud cycle between DSP boots, ABOX CPU end state

Branch `crownlte-audio-a2c` from `crownlte-audio-a2b` efd090ce4 (A2b r2,
Sol R3 APPROVE). Read `audio-a2.md` and `audio-a2b.md` first. A2c keeps
their rules (watchdog deadline 700 s, containment until reset, fault
sink/hold, `irq_lock` masking of the ABOX IRQ, no codec/amp/PMIC/EFS
writes, reset fallback) and changes only what section 3 lists. Build only;
not run on the phone; not Sol-reviewed yet.

## 1. Why: the A2b r2 trial (2026-11-13, pack 538e2b89)

Logs on the PC: `trial-romram-20261104/audio-a2b-r2/` (`serial-ready.bin`,
`first-return-pmsg.bin`).

- **Boot 1 PASS** (the first DSP boot on 6.12): firmware 7/7, CPU on at
  60.587877 s (`abox_cpu_enable(1): STATUS=0x1 after 16 us`), first IPC
  (system msg 0xc0) at 60.688801 s (+101 ms), `Calliope is ready to sing
  (version:CRL0)` after 143 ms, 0 SysMMU faults, 0 sinks, `ABOX_RESUME`
  acked, DSP ran 1000 ms, `ABOX_SUSPEND` acked, WFI seen
  (STANDBY=0x10000000), CPU off (STATUS=0x20000), SYSPOWER_CTRL=0.
- **Boot 2 FAIL**: SRAM/DRAM/IVA copied again, ext 7/7, CPU on at
  61.774899 s (`STATUS=0x1 after 12 us`), then no IPC at all for 5 s
  (ipc_rx stayed 45). The firmware log ring (in the freshly copied DRAM
  image, so written by boot 2) ends at firmware time 0.041631 s with
  `[ERAP:INFO] ERAP thread was started`, after `Init OEM component` and the
  PCM threads. ABOX CPU registers: all 0 except R13 0x0000aa90, PC
  0x0000226a. Stop: `ABOX_SUSPEND ipc NOT acked`, WFI seen, CPU off.
- **End-state bug**: `end: PMU ABOX_CPU_CONFIGURATION LOCAL_PWR_CFG back to
  1` (the value found at boot) and then `pmu (after): ...
  ABOX_CPU_STATUS=0x1 ... ABOX_CPU_STANDBY=0x0`: writing "as found" powered
  the ABOX CPU up again, while the result line said `dsp=off`.
- Result: `FAIL boots=1 ... ipc_rx=45 dsp=off fails: no-ready-to-sing`.
  Clean restart, back on Lineage.

## 2. Evidence

### 2.1 What 4.9 does between a DSP stop and the next start (9810)

`/root/crownlte-hid-kernel`, `sound/soc/samsung/abox/abox.c` unless noted.

| Step | 4.9 on 9810 | A2b r2 |
|---|---|---|
| stop | `abox_disable()` :5617: `abox_cpu_pm_ipc(false)` (:4837, ABOX_SUSPEND + WFI poll), `abox_request_dram_on(false)` :5635, regcache cache-only, pins "idle", `abox_pad_retention(true)` :5638, `clk_disable(cpu)` :5640, GIC IRQ off. **No PMU ABOX CPU write**: `abox_cpu_enable(false)`/`abox_cpu_power(false)` (:5555/:5556) only run under `is_secure_gic()`, which is `chipid == 0xE8895000` (`abox_util.c`:143), i.e. 8895 only | SUSPEND + WFI poll, then PMU ENABLE_CPU=0, LOCAL_PWR_CFG=0 (the 8895 path), SYSPOWER_CTRL=0 |
| between | runtime PM autosuspend (500 ms, :6209) → genpd pd-aud off, allowed as soon as `abox_is_on()` (:677, `data->enabled`) is false (`drivers/soc/samsung/exynos-pd.c`:159, :212 `exynos_pd_power_down_ok_aud()`). `cal_pd_control(0xB1380000, 0)` = `pmucal_local_disable()` (`cal-if/pmucal_local.c`:76): CMU_AUD save (`aud_save`), DTZPC save SMC 0x82000410 for `need_smc` 0x17C10204 (`exynos-el3_mon.c`:327), `aud_off` (AUD_CONFIGURATION 0, wait STATUS 0). The whole ABOX (CPU, GIC, SRAM, timers, SysMMU) loses power | nothing: pd-aud stays on |
| start | genpd on: `aud_on`, DTZPC restore SMC (`pmucal_local.c`:42), CMU_AUD restore; then `abox_enable()` :5529: MISC_CON, clocks, regcache sync, `abox_gic_init_gic()` :5585 (`abox_gic.c`:127: PMR 0xff, DIST_CTRL 3, 40 priority words 0x10101010, CPU_CTRL), `abox_download_firmware()` :5589 (full SRAM/DRAM/IVA copy + ext: **no warm start**), DRAM on, `abox_cpu_power(true)` :5601, `abox_cpu_enable(true)` :5602, pad retention off | the same GIC init, MISC_CON, full download, DRAM request, CPU power + enable |
| failsafe restart | `abox_failsafe.c`:41/:87 `pm_runtime_put()/get()`: the same pd-aud cycle | n/a |
| panic only | `exynos_abox_panic_handler()` :144: SUSPEND, `0x504E4943` ("PNIC") at the SRAM end, CPU enable/power off and on, no pd-aud cycle. The firmware's reset vector checks exactly that word (SRAM 0x2ed0: word 0x30ffc == 0x504E4943 → 0x2624) and only dumps | n/a |

So the one thing 4.9 does that A2 did not is the pd-aud power cycle: 4.9
never restarts the DSP for normal use in an ABOX that was not just reset.
Save/restore of ABOX registers (regcache) is a no-op for A2, which writes
no other ABOX SFR; L2C/TCM: `ABOX_SYSREG_L2_CACHE_CON` is only written for
the SHARE_VTS_SRAM quirk; no ABOX reset bit exists in the 4.9 driver.

### 2.2 Firmware: what boot 2 waited for

Disassembly of `calliope_sram.bin` (the phone's file, 34784 bytes; Thumb
unless noted).

- Reset (vector 0x20 → 0x2964, ARM): 0x2ed0 checks the PNIC word; MPIDR
  != 0 parks; SCTLR/ACTLR, mode stacks (top 0x1e8e8), C init 0x17ac.
- IRQ entry 0x2cd8 (ARM): reads GICC_IAR (0x17CF200C), calls
  `table[id]` (table at SRAM 0x10564) with IRQs enabled, and writes
  GICC_EOIR (0x17CF2010) at 0x2dc4 **only after the handler returns**.
- `table[1]` = 0x3021 (registered at 0x26b4): the IPC_SYSTEM handler,
  reads the message at SRAM 0x30000. msgtype 1 (ABOX_SUSPEND), 0x30aa:
  log "A-Box suspend", disable SPIs 0x22..0x24 (0x30ba-0x30c8), stop the
  ABOX timers (0x28c2: SFR 0x600 + n*0x20 ← 2), ack (0 → 0x302fc at
  0x3108), `cpsid i`, cache/MMU work (0x480, 0x1b52), **WFI at 0x313c**,
  wake-up continues at 0x313e ("wakeup from suspend"). The DSP therefore
  sits in WFI inside its SGI 1 handler: SGI 1 acknowledged, never EOI'd.
- The A2 stop then powers the CPU off. The ABOX GIC is in pd-aud, not in
  the CPU island, so SGI 1 stays active in the DSP's banked GIC state
  (GICD_ISACTIVER0 of CPU interface 0 and its running priority).
- Boot 2's firmware GIC init (0x104c → distributor 0xe94, CPU interface
  0xfc2): disables and sets every SPI to priority 0x7f, target CPU 0,
  group 0; SGIs/PPIs to priority 0x7f; GICC_CTLR 3, PMR 0xff, BPR 0. It
  never writes ICACTIVER/ICPENDR or the active-priority registers (0xe52
  only reads ISACTIVER/ISPENDR).
- The RTOS tick: 0x2278 programs ABOX timer 0 (SFR 0x604/0x608/0x60c,
  reload 0x6590 = 26000, 1 kHz at 26 MHz) and enables SPI ID 34 (0x22).
- GICv2 signals an interrupt only if its priority is higher than the
  running priority. With SGI 1 still active at 0x7f and every interrupt
  at 0x7f, neither the tick nor any IPC can be delivered (SGI 1 itself is
  active and cannot be taken again).
- That is exactly boot 2: the firmware ran without interrupts up to the
  point where its threads were created (log up to t=41.6 ms; boot 1 needed
  another ~60 ms of tick-driven waits before its first IPC), then every
  task blocked. SRAM 0x78b8 hands 0x2265 (`0x2264: wfi; b 0x2264`) to the
  scheduler next to priority 0xff: the idle task. PC 0x226a is the sample
  right after it, all registers 0 except SP 0xaa90, and the stop saw WFI
  but no SUSPEND ack (SGI 1 cannot be taken).
- The AP cannot clear that state: the DSP sends to the AP with SGI target
  list 4 (0x2fac → 0xe7e, GICD_SGIR) and the AP sends to target list 1
  (`a2_ipc_send()`): the AP is CPU interface 2, the DSP interface 0.
  GICD_ISACTIVER0/ICACTIVER0 and the CPU-interface priority state are
  banked per interface; the AP's accesses only reach its own bank. Only a
  reset of the ABOX GIC (pd-aud power) clears it.

What boot 1 left that boot 2 read: the DSP's GIC interface state. Every
other piece was written again (SRAM copied and the rest zeroed, DRAM/IVA
copied and zeroed, timers reprogrammed by the firmware, VSS windows zero
is the "not started" state and boot 2 got past that point).

### 2.3 End state of the ABOX CPU

PMU 0x14060000 (always on). Meaning from 4.9 (`abox_cpu_power()`,
`abox_cpu_enable()`, `abox_cpu_pm_ipc()`) and the A2/A2b readbacks:

| Register | Bit | Meaning |
|---|---|---|
| ABOX_CPU_CONFIGURATION 0x415c | 0 LOCAL_PWR_CFG | power request for the ABOX CPU: 1 = power up, 0 = power down (`abox_cpu_power()`) |
| ABOX_CPU_STATUS 0x4160 | 0 | CPU powered (`abox_cpu_enable()` polls it). Bit 17 (0x20000) has read as set whenever bit 0 was 0; not relied on |
| ABOX_CPU_OPTION 0x4164 | 28 ENABLE_CPU | the powered CPU may run (`abox_cpu_enable()`) |
| ABOX_CPU_STANDBY 0x3804 | 28 STANDBYWFI | the CPU is in WFI (`abox_cpu_pm_ipc()`) |

Readbacks: SBoot state CONFIGURATION 0x1 / STATUS 0x20000 / OPTION 0 /
STANDBY 0x10000000 (a request of 1 that SBoot's sequence left with the CPU
down); after each A2 stop 0 / 0x20000 / 0; r2 end wrote 1 back → STATUS
0x1, STANDBY 0: with pd-aud on, LOCAL_PWR_CFG 1 is a power-on request and
the PMU acts on the write. 4.9 on 9810 leaves CONFIGURATION 1 and
ENABLE_CPU 1 after `abox_disable()` (never cleared on 9810) and the CPU
has no power only because pd-aud is then off. A2 ends with pd-aud on (as
SBoot left it), so the idle state it must leave is LOCAL_PWR_CFG 0,
ENABLE_CPU 0, STATUS bit 0 = 0.

## 3. Changes

### 3.1 pd-aud power cycle between boots (`a2_pd_aud_cycle()`)

Before boot N+1 (N >= 1), only after boot N returned 0 (stop CLEAN:
SUSPEND acked, WFI, CPU off confirmed, SYSPOWER_CTRL 0) and with the usual
pre-boot checks (watchdog margin, diagnostic restart ready, no SysMMU
fault state):

1. Refuse unless the IRQ mask is OPEN, no bus suspicion, the PMU reads the
   ABOX CPU down (STATUS bit 0, ENABLE_CPU, LOCAL_PWR_CFG all 0) and
   pd-aud reads on (PMU AUD_STATUS 0xf and `cal_pd_status()` 1). Log the
   ABOX GIC state (`gic (before the pd-aud cycle)`).
2. ABOX GIC IRQ off on the Linux side (`disable_irq()`), then
   `exynos_iommu_a2_pd_off_prepare()` (3.2).
3. `cal_pd_set_smc_id(0xb1380000, 0x17c10204)` (4.9 sets it from the
   pd-aud DT node; the 6.12 G3D code does the same for its domain).
4. `cal_pd_control(0xb1380000, 0)`: the unmodified 4.9 off sequence. Check
   AUD_STATUS 0 and CAL status 0. 10 ms off.
5. `cal_pd_control(0xb1380000, 1)`: the 4.9 on sequence (DTZPC restore,
   CMU_AUD restore). Check AUD_STATUS 0xf and CAL status 1; PMU snapshot;
   the ABOX CPU must read down.
6. `exynos_iommu_a2_pd_on_restore()` (3.2), then the AUD clock rates and
   the GIC state again (`gic (after the pd-aud cycle)`).
7. Boot N+1 as before (GIC init, MISC_CON, download, DRAM request, PMU
   power + enable; the IRQ is enabled again in `a2_boot_once()`).

Failures, all without starting the DSP again:

| Where | Handling | fails |
|---|---|---|
| step 1 or 2 refused | nothing powered off | `pd-aud-cycle (...)` |
| off fails (timeout or error, any AUD_STATUS) | the full 4.9 power-on always runs first (cancels the off request, restores DTZPC and CMU_AUD); the SysMMU is programmed again only if that power-on returned 0 and reads on | `pd-aud-off` |
| on returns an error, or AUD_STATUS/CAL do not read on | `pd_lost`: nothing inside pd-aud is touched again (not even the SysMMU), IRQs stay masked, no DSP; the boot ends via the reset fallback (watchdog final stop, then diagnostic restart) | `pd-aud-lost` |
| SysMMU readback wrong | IRQ stays masked, no DSP | `sysmmu-restore` |

### 3.2 ABOX SysMMU across the cycle (`drivers/iommu/exynos-iommu.c`)

The containment rule stays literal: the runtime-PM reference is not
dropped, the domain stays attached, and no CTRL_DISABLE (bypass) write
happens. While pd-aud is off nothing of the ABOX has power, so nothing can
be translated or bypassed; after power-on the SysMMU is programmed before
any ABOX master is enabled.

- `exynos_iommu_a2_pd_off_prepare(master)`: only for the A2-guarded
  SysMMU of that master; refuses if it is held, not active, already off,
  or has INT_STATUS pending (rechecked after `disable_irq()`, which waits
  for a running handler). Then `active = false` (the map/unmap TLB paths
  do no MMIO) and `pd_off = true`, IRQ masked.
- `exynos_iommu_a2_pd_on_restore(master)`: the 4.9 enable writes
  (CTRL 0x7, CFG, PT_BASE + flush, CTRL 0x5; the same `__sysmmu_program()`
  that `__sysmmu_enable()` now uses), readback must show CTRL enabled and
  not blocked with our PT_BASE; then `active`, IRQ unmasked. Otherwise
  -EIO and the IRQ stays masked.
- The probe stores the IRQ number. Normal enable/disable are unchanged
  (same writes, same log line).

### 3.3 End state and the `dsp=` field

- The "restore as found" write is gone. If A2 powered the CPU in this
  run and stopped it, the end writes ENABLE_CPU 0 and LOCAL_PWR_CFG 0
  again (already 0 after every stop) and polls STATUS bit 0 off (100 ms);
  if A2 never powered it, the PMU is not written.
- `a2_finish()` reads STATUS and OPTION last: `dsp=off` only if STATUS
  bit 0 and ENABLE_CPU both read 0, `dsp=ON` otherwise, `LEFT-RUNNING`
  for an unconfirmed stop (unchanged), with the raw values. A PASS with
  `dsp` not off becomes `FAIL ... fails: dsp-not-off-at-end`.
- Result line: `pd_cycles=N` added.

## 4. Expected lines (PASS)

```
audio selftest A2: boot 1: abox_cpu_enable(1): STATUS=0x1 after N us
exynos9810-abox-boot 17c50000.abox: Calliope is ready to sing (version:CRL0)
audio selftest A2: boot 1: ABOX CPU off (STATUS=0x20000)
audio selftest A2: gic (before the pd-aud cycle): CTLR=0x3 active ... pending ... enabled ...
audio selftest A2: boot 1: pd-aud cycle step 1: ABOX GIC interrupt off (Linux side), SysMMU IRQ masked
exynos-sysmmu 17e00000.sysmmu: A2c: IRQ 1xx masked, registers about to be lost with the power domain ...
audio selftest A2: boot 1: pd-aud cycle step 2: cal_pd_control(0xb1380000, 0) ...
audio selftest A2: boot 1: pd-aud off (AUD_STATUS=0x...0 after N us); ABOX, its GIC and SysMMU unpowered
audio selftest A2: boot 1: pd-aud cycle step 3: cal_pd_control(0xb1380000, 1) ...
audio selftest A2: boot 1: pd-aud on (0, AUD_STATUS=0x...f after N us)
audio selftest A2: pmu (after the pd-aud cycle): AUD_STATUS=0x...f ABOX_CPU_CONFIGURATION=0x0 ABOX_CPU_STATUS=0x20000 ...
audio selftest A2: boot 1: pd-aud cycle step 4: ABOX SysMMU programmed again with the A2 domain
exynos-sysmmu 17e00000.sysmmu: A2c re-enable after the power cycle #2 for 17c50000.abox: CTRL 0x4 -> ...; readback CTRL=0x5 ... PT_BASE=<as enable #1> ...
exynos9810-abox-a2 abox-a2: AUD clocks (after the pd-aud cycle): pll ... (same rates as at probe)
audio selftest A2: gic (after the pd-aud cycle): CTLR=0x0 active 0... pending 0... enabled ...
audio selftest A2: boot 2: abox_cpu_enable(1): STATUS=0x1 after N us
exynos9810-abox-boot 17c50000.abox: Calliope is ready to sing (version:CRL0)
audio selftest A2: boot 2: ABOX CPU off (STATUS=0x20000)
audio selftest A2: end: ABOX CPU left powered down (as found: CONFIGURATION=0x1 OPTION=0x0, not written back): ENABLE_CPU=0, LOCAL_PWR_CFG=0
audio selftest A2: pmu (after): ... ABOX_CPU_CONFIGURATION=0x0 ABOX_CPU_STATUS=0x20000 ABOX_CPU_OPTION=0x0 ...
audio selftest A2: PASS boots=2 version=CRL0 boot_ms_max=N faults=0 sinks=0 fw_faults=0 ipc_rx=N pd_cycles=1 dsp=off(STATUS=0x20000 OPTION=0x0)
```

The "before" GIC line shows the SPI state the AP can see (the DSP's SGI 1
is in a bank the AP cannot read); after the cycle the distributor is
expected at its reset values (CTLR 0, no SPI active or pending; SGI enable
bits of word 0 may read as 1 on a GIC-400). The SysMMU CTRL before the
re-enable is expected at its reset value (0x4 was the SBoot value). The
exact reset values are not known beforehand: no check depends on them,
the checks use only the masks named above.

## 5. Failure signatures

| Signature | Meaning | Next |
|---|---|---|
| `boot 2: no "ready to sing"` after a clean `pd-aud on` and SysMMU re-enable | the GIC was not the only stale state, or the reset did not reset it: compare the two `gic (...)` lines, firmware log tail, PC | report; A5 input |
| `pd-aud off failed (-110, AUD_STATUS=...)`, `fails: pd-aud-off` | PMUCAL wait timed out (a Q-channel/LPI did not accept). 4.9 would not force it either: `exynos-pd.c` retries only -4 and its forced-off preparation is empty. A2c then runs the full 4.9 power-on (cancels the request, restores DTZPC and CMU_AUD) before touching anything inside pd-aud; the SysMMU is reprogrammed only if that power-on completed | report; boot ends normally if the power-on completed, else as `pd-aud-lost` |
| `pd-aud power-on not completed ...`, `fails: pd-aud-lost` | the power-on returned an error or STATUS/CAL do not read on (DTZPC or CMU_AUD restore not proven): nothing inside pd-aud is touched again (not even the SysMMU), IRQs stay masked | the boot ends via the reset fallback (watchdog final stop, then diagnostic restart); report the last pstore line |
| SError / `Asynchronous SError Interrupt` right after `pd-aud on` | DTZPC not restored for the non-secure side (SMC refused) or CMU_AUD not accessible | the boot resets (panic or watchdog); report the last pstore line |
| `A2c: re-enable not confirmed by the readback`, `fails: sysmmu-restore` | SysMMU did not take the configuration: no DSP start, IRQ masked | report |
| `A2c: not ready for a power cycle (held ..., INT_STATUS ...)` | a SysMMU fault was pending at the end of boot 1 | report (also visible as faults/sinks) |
| `dsp=ON(STATUS=0x1 ...)`, `fails: dsp-not-off-at-end` | the ABOX CPU reads powered at the end: the end-state fix did not hold | report the `pmu (after)` line |
| `exynos-sysmmu 17e00000.sysmmu: disabled (bypass)` | must never appear (containment) | report |

Unchanged A2/A2b signatures (watchdog, hold, sink, unconfirmed stop) still
apply.

## 6. Risks

- **First pd-aud power cycle on 6.12.** The sequence is the unmodified 4.9
  CAL one and the same CAL/DTZPC path (`cal_pd_control()`, SMC 0x82000410)
  already power-cycles G3D on 6.12, but the AUD DTZPC target 0x17C10204 has
  not been through EL3 on 6.12. Failure modes: an error return (handled,
  section 3.1) or an SError on the first access after power-on (the boot
  resets; no hardware is driven).
- **Other residents of pd-aud lose their registers**: CMU_AUD (saved and
  restored by CAL), SYSREG_AUD (MISC_CON written again by A2), ABOX
  SFR/SRAM/GIC (A2 re-initialises them), the ABOX SysMMU (3.2) and
  `pinctrl@17c60000` (gpb0..gpb2, the AUD pads). Nothing in this vehicle
  uses those pins and the mainline pinctrl driver only touches its
  registers when a pin is requested or on system suspend (refused by A2).
  A2c does not write pad retention (`PAD_RETENTION_ABOX_OPTION`,
  `GPIO_MODE_ABOX_SYS_PWR`, both logged): during the cycle the AUD pads
  may pass through their reset state. The codec is held in reset, both
  amps are disabled and unbound, BT does not use these pads: nothing can
  sound.
- **A concurrent reader of CMU_AUD** (debugfs clk_summary) during the
  ~10 ms off window would stall the bus. Nothing in the ROM-RAM vehicle
  does that.
- **SysMMU without runtime PM**: the restore is a direct register write
  under the owner `rpm_lock`; if a later change released the runtime PM
  reference, the normal resume path would program it again as before.
- **4.9 timing differs**: 4.9 releases pad retention and runs at the 4.9
  CPU gear; A2 runs at the boot DVFS level (as in A2/A2b).
- Everything in `audio-a2b.md` section 6 still applies.

## 7. Build and artifacts

| Item | Value |
|---|---|
| commits | 57854b191 iommu/exynos (SysMMU across the pd-aud cycle), f190d497c A2 driver (pd-aud cycle, end state), then this document |
| build | `make O=/mnt/ssd/a2c/out ARCH=arm64 LLVM=-18`, config = A2b r2 (sha256 197e5ff6..., olddefconfig unchanged); W=1 clean for `exynos-iommu.c` and `exynos9810-abox-a2.c`; full build only the existing bcmdhd warnings; a second `make Image` rebuilt nothing |
| Image | sha256 d46e17129c951e5c5634fcbcc00ab81e6c602c95418af3951113e275f2a822a2 (`/mnt/ssd/a2c/ko-audio-a2c`) |
| DTB | `exynos9810-crownlte-romram-audio-a2.dtb` 18fb1b41 (unchanged; no DT change needed) |
| ramdisk | `rom-ram/build-32` 82771399 |
| shim | bbea959, parent RECOVERY a8198be0, restore RECOVERY 8763860c |
| pack | `rom-ram/pack-romram-audio-a2c/recovery.img` sha256 e891b51957bde90f8b207e459a7931d8479312de8aaafb6b9a7d4b539a984e76 (68149248 bytes, mode 0600: contains the device MAC addresses, never publish; no ABOX firmware inside) |
| PC copy | `C:\Users\Patrick\tools\trial-romram-20261104\audio-a2c\` (recovery.img, manifest.json, PROVENANCE.txt) |

Run: the ROM-RAM procedure of A2/A2b (READY, PROBE, START); PASS line at
~60-70 s, section 4.
