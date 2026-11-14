# crownlte 6.12: audio stage A2b, VSS windows and SysMMU fault sink

Branch `crownlte-audio-a2b` from `crownlte-audio-a2` 6f19a274c (fix round 4).
Read `audio-a2.md` first: A2b keeps its design (gate, watchdog deadline
700 s, containment, reset fallback, no codec/amp/PMIC/EFS writes) and only
changes what is listed in section 3. Build only; not run on the phone yet;
not Sol-reviewed yet.

## 1. Why: the fix4 trial (2026-11-13, pack c61cc4d0)

FAIL, safe. Logs on the PC: `trial-romram-20261104/audio-a2-fix4/`
(`serial-ready.bin` up to 60.538 s, `first-return-pmsg.bin` up to 65.508 s).

- Firmware 7/7, `boot 1: SRAM 34784 + DRAM 2513712 + IVA 57728 bytes copied`,
  `abox_cpu_enable(1): STATUS=0x1 after 9 us` (60.480 s).
- 57 ms later: `17c50000.abox: [WRITE] PAGE FAULT occurred at 0xa0670000`,
  Lv1 entry 0x880a1501 (the zero-lv2 link: unmapped), FAULT_INFO 0x100001.
  The same write faulted again and again: #1 60.537078, #2 .537251, #3
  .537370, #4 .537489, #5 .537611, #6 .537645 ... #18 .538062. Once the A2
  handler stopped printing (after #4) the faults came every 26-36 us. The
  global SysMMU rate limit (8, then 10 per 5 s) hid the rest; nothing shows
  that the train ever stopped.
- The per-fault reports (3 SysMMU lines + 7 A2 lines each) stalled the USB
  serial console at 60.538 s.
- 65.508 s: `boot 1: no "ready to sing" within 5000 ms (ipc rx 0, gic spi
  0)`, then the GPR dump (ABOX SFR reads, fine), PC 0x000024e2. Nothing more
  was logged. The next action of A2 was `a2_stop()` → `a2_ipc_send(
  ABOX_SUSPEND)`: a write to ABOX SRAM and the ABOX GIC with IRQs off, then a
  log line within 110 ms that never came. The SoC reset by watchdog
  (rst_stat 0x20000000) and came back to LineageOS by itself.

Reading: an unmapped DSP access never completes on this SysMMU (section
2.3), and the AP's ABOX access in the stop path most likely hung behind it
(inferred: the last line before it is in pstore, the line after it is not).

## 2. Evidence

### 2.1 IOVA windows of the 4.9 driver (`/root/crownlte-hid-kernel`)

| IOVA | 4.9 size and backing | When 4.9 maps it | Evidence | A2b |
|---|---|---|---|---|
| 0x80000000 DRAM fw | 18 MiB, `dmam_alloc_coherent` | probe | `abox.h:354-355`, `abox.c:6049-6058` | as A2 (private) |
| 0x90000000 IVA fw | 512 KiB, `dmam_alloc_coherent` | probe | `abox.h:356,367`, `abox.c:6060-6069` | as A2 (private) |
| 0x10000000 chip-ID | 1 page, identity to the chip-ID registers | probe | `abox.c:6082` | as A2: private RAM snapshot |
| **0xA0000000 VSS firmware** | `shm_get_vss_size()` at `shm_get_vss_base()` = CP shm base + cp_size, i.e. modem shared memory; size from the CP memory map "VSS" entry, else DT `shmem,vss_size` = 0x700000 (7 MiB) | probe | `abox.h:368`, `abox.c:6071-6074`, `drivers/misc/mcu_ipc/shm_ipc.c:227-235,600-604,658-659`, DT `exynos9810-crownlte_eur_open_26.dts:12600-12607` | **new: 7 MiB private zeroed RAM** |
| **0xA1000000 VSS parameter** | `shm_get_vparam_size()` at base + cp + vss + ipc + zmb (modem shm); size only from the CP memory map "VPA" entry (no DT fallback) | probe | `abox.h:369`, `abox.c:6076-6080`, `shm_ipc.c:237-246,605-608` | **new: 2 MiB private zeroed RAM** (the firmware's MMU maps 2 MiB, 2.2) |
| 0xD0000000 dump | `abox_rmem` reserved memory, 40 MiB at 0xFB200000 | `abox_debug` probe | `abox.h:370`, `abox_dbg.c:131-138,498-520`, DT `:22-24` | not mapped: the firmware's MMU has no entry for it (2.2) |
| 0x91/0x92/0x93/0x94000000 RDMA/WDMA/COMPR/VDMA | PCM buffers | stream open / hw_params, not at boot | `abox.h:359-366`, `abox_rdma.c:508,1330,1798,1864`, `abox_wdma.c:143`, `abox_vdma.c:373` | not mapped (sink if touched) |
| 0x90000000 + n MiB IVA memory | `ABOX_IVA_MEMORY(_PREPARE)` | on IVA IPCs, not at boot | `abox.c:5226-5363` | not mapped |

`PHSY_VSS_FIRMWARE` 0xFEE00000 / 6 MiB (`abox.h:371-372`) is defined but
not used anywhere in `sound/soc/samsung/abox/`.

What 4.9 writes into those windows before or at boot:
- `abox_vss` probe: `writel(0, VSS base + magic_offset)` with DT
  `magic_offset` = 0x600000 (`abox_vss.c:50-62`, DT `:10229-10232`).
- ext firmware: area 2 is the VSS window (`abox.c:5050-5052`), but all 8
  crownlte `ext_bin` nodes are area 1 (DRAM; DT `:10240-10303`). Nothing is
  copied into VSS by the ABOX driver.
- The VSS image itself belongs to the modem: the CP boot loads it into the
  CP shared memory; the ABOX is told to start VSS only on
  `MODEM_EVENT_ONLINE` → `ABOX_START_VSS` (`abox.c:5815-5830`).

So at ABOX boot 4.9 gives the firmware "VSS not started": magic 0, and
whatever the modem has put there. A2b gives zeros, which is the same state
for the two words the firmware checks (2.2). It does not need the content
to boot as far as the code shows; if it did, the result is
`no-ready-to-sing` with `sinks=0` (section 6), not damage.

4.9 panics on every SysMMU fault: `exynos_sysmmu_irq()` ends in
`panic("Unrecoverable System MMU Fault!!")`
(`drivers/iommu/exynos-iommu.c:178-194`); the ABOX fault handler only prints
the GPRs (`abox.c:129-137,6083`). A working 4.9 boot therefore never
touches an unmapped IOVA.

### 2.2 What the firmware maps and writes

Firmware from the phone's `/vendor/firmware` (copy on gekko,
`rom-ram/testroot/vendor/firmware`, same sizes as the trial):
`calliope_sram.bin` b24bf5fa, `calliope_dram.bin` 2c26b1c4,
`calliope_iva.bin` 238fac89. Disassembled as Thumb-2 (`llvm-objdump-18`),
work files in gekko `/mnt/ssd/a2b/fw/`.

The Calliope (Cortex-A7) builds its own MMU table at SRAM 0x24000
(TTBR0 written at SRAM 0x1b3a) with identity 1 MiB sections
(`map_sections(table, va, count, attr)` at SRAM 0x1f1c). The boot table
(SRAM 0x19c0..0x1b34):

| VA = IOVA | size | notes |
|---|---|---|
| 0x00000000.. | lv2 pages (SRAM 0x1f40) | ABOX SRAM |
| 0x10000000 | 1 MiB, device | chip-ID |
| 0x10C00000, 0x17C00000, 0x17D00000 | 1 MiB each, device | ABOX-internal windows (4.9 does not map them in the SysMMU) |
| 0x80000000 | 18 MiB in pieces | DRAM firmware |
| 0x90000000 | 8 x 64 KiB (lv2 at 0x28400) | IVA firmware |
| 0x91000000, 0x92000000, 0x93000000 | 16 MiB each | PCM buffers |
| **0xA0000000** | **6 MiB**, normal | VSS firmware |
| **0xA0600000** | **1 MiB**, other attribute | VSS mailbox/magic |
| **0xA1000000** | **2 MiB** | VSS parameter |
| 0xC0000000, 0xC0100000, 0xC0800000 | 1 MiB each, device | not mapped by 4.9 either |

There is no entry for 0xD0000000 (dump), and no code forms 0xD0000000.
6 + 1 MiB = the DT `shmem,vss_size` 0x700000.

The fault address:
- DRAM 0x80002d58: `ldr r1, =0xA0670000; str 0, [r1]; bx lr`. It is reached
  from SRAM 0x108a (`blx` veneer at 0x56e8 → 0x80002d59) during early
  boot, right before the init at 0x80001032 (the GPRs and PCs in the fix4
  fault dumps, 0x80001082.. and R5 0x9924, are that init).
- DRAM 0x80005424 reads it back: `if (*(u32 *)0xA0670000 == 0xAB0CAB0C)`
  it calls the function pointer at +0xC. So 0xA0670000 is a VSS-side
  interface descriptor (magic + entry points) in the VSS mailbox section;
  the ABOX clears it at boot, and VSS fills it once it runs. With zero, the
  ABOX never calls into VSS.
- SRAM 0x55d6..0x5604 polls 0xA0600000 (the 4.9 `magic_offset` word) for
  0xFACEBA98 with a sleep in between; SRAM 0x558e..0x55d2 write +0x8, +0xC,
  +0x18, +0x1C. 4.9 sets that word to 0 at probe; A2b's buffer is zero.

### 2.3 SysMMU behaviour on a fault (9810, "legacy v7")

- On a fault the SysMMU blocks and stalls the transaction (the existing
  6.12 handler comment: "SysMMU is in blocked state when interrupt
  occurred"). The 6.12 handler clears INT_STATUS and writes CTRL 0x5
  (unblock).
- After the unblock the stalled access is walked again: the same write
  faulted 18+ times in 1 ms (2.1 timing), although the firmware stores it
  once (2.2). With the entry still empty this never ends.
- There is no abort or "terminate" response on this SoC: 4.9 has CTRL
  0x0/0x3/0x5/0x7 only and panics on every fault; the v7 VM
  `CTRL_VM_FAULT_MODE_STALL` bit is for SysMMUs with a VCR, which the 9810
  has not.

So "handled, unblock" without a mapping leaves the DSP access outstanding
forever, and an AP access to the ABOX can hang behind it.

## 3. Changes

| Commit | Content |
|---|---|
| c74c27b70 | `drivers/iommu/exynos-iommu.c`, `include/soc/samsung/exynos9810-sysmmu-sink.h`: fault sink API and the A2 SysMMU fault policy |
| 08fcbd8b9 | `drivers/soc/samsung/exynos9810-abox-a2.c`: VSS windows, sink, fault handler, stop path |
| (next) | this doc |

### 3.1 VSS windows (item 2)

At probe A2b allocates and maps, next to the A2 windows:
- 0xA0000000, 7 MiB (`VSS_FIRMWARE_SIZE`, = DT `shmem,vss_size` and the
  firmware's 6 + 1 MiB sections);
- 0xA1000000, 2 MiB (`VSS_PARAMETER_SIZE`, = the firmware's 2 sections; the
  4.9 size comes from the CP memory map table, not available offline).

Both are private zeroed pages (1 MiB chunks, 64 KiB fallback; the
cacheable alias is cleaned), never the modem memory, never shared with
another master. Nothing is copied into them (4.9 copies nothing either;
the magic word stays 0). They stay allocated until the reset like the
other A2 buffers. The dump window and the PCM windows stay unmapped
(2.1, 2.2).

### 3.2 Fault sink (item 3)

One more private zeroed 1 MiB buffer (an order-8 buddy block, so 1 MiB
aligned) is the sink. When the ABOX faults:

1. SysMMU IRQ (`exynos_sysmmu_irq()`, A2 SysMMU only, `data->a2` = legacy
   v7 + `samsung,abox-a2-guard`): full report (`fault #n, INT_STATUS,
   STATUS` + fault line + PT_BASE/Lv1/FAULT_INFO) for the first 2 faults,
   then at most one summary line per 100 ms (`faults #a..#b: N in the last
   M ms, last WRITE PAGE FAULT at X`). The DPU SysMMUs keep the old policy.
2. A2 handler (`a2_iommu_fault()`): one line for faults 1 and 2, the DSP
   registers for fault 1 only, then `exynos_iommu_map_fault_sink()`:
   - empty lv1 entry → a 1 MiB section to the sink;
   - lv1 entry with an lv2 table and an empty lv2 entry → one 4 KiB page
     (sink + the page offset in the section), e.g. 0x90080000.. or
     0x10001000..;
   - the page-table lock is only tried (the map path takes pgtablelock →
     domain lock → instance lock, the IRQ holds the instance lock), no
     allocation.
   On success it returns `EXYNOS_SYSMMU_FAULT_SINK`, logs `IOVA X ... backed
   by the private 1 MiB sink (sink #k)` for the first 8 sinks, and the IRQ
   handler range-invalidates the TLB for that section, clears and unblocks:
   the stalled access completes into the sink. Each section (or page) can
   fault once.
3. If the lock is busy, the access is walked again and the next fault
   retries (at most 1000 times in a row). If the entry is not empty
   (-EEXIST: not a missing mapping, or a fault repeated after the sink was
   installed) or the retries are used up: `EXYNOS_SYSMMU_FAULT_HOLD`. The
   IRQ handler then leaves the SysMMU **blocked** (INT_STATUS pending) and
   masks its IRQ until the reset (`asked to hold: SysMMU left blocked`):
   nothing of the ABOX reaches memory any more and there is no fault train.

Containment (audio-a2.md 3.2 step 9) is unchanged: the SysMMU is never
put in bypass, the runtime-PM reference is never dropped, suspend is
refused. The DSP only ever reaches A2's own pages: DRAM/IVA/VSS buffers,
the chip-ID snapshot and now the sink. Any fault still FAILs the test
(`faults=N`, `fails: sysmmu-faults`); the sink only keeps the DSP and the
bus from stalling.

### 3.3 Stop path (item 4)

- Every step is logged before it runs: `boot N: stop: step 1: ABOX_SUSPEND
  ipc (SRAM mailbox, ABOX GIC SGI, ack poll up to 10 ms)`, `step 2: ...
  poll PMU ABOX_CPU_STANDBY WFI (up to 100 ms)`, `step 3: ABOX CPU off`,
  `PMU ABOX_CPU_OPTION ENABLE_CPU=0, ... then poll ABOX_CPU_STATUS off (up to
  100 ms)`, `ABOX CPU reads off (STATUS=..): SYSPOWER_CTRL=0`; also before
  the GPR dump, the log tail, `ABOX_RESUME`, the ABOX GIC IRQ off and the
  PMU restore at the end. The last pstore line names the step a hang
  happened in.
- `a2_bus_suspect()`: if the SysMMU is held, or the latest fault is still
  unresolved, A2 does not touch the ABOX (SRAM, GIC, SFR, no GPR dump) or
  the ABOX CPU power at all. The DSP then counts as left running
  (`A2_STOP_UNCONFIRMED`), no further boot starts, `fails: sysmmu-hold`, and
  the existing bounded fallback ends the boot: CL0 watchdog final stop
  (~30 s), else the diagnostic emergency restart, else `orderly_reboot()`.
  `.shutdown` skips the CPU-off in the same case.
- The bounded polls are unchanged (IPC ack 10 ms, WFI 100 ms, CPU off
  100 ms).

## 4. Expected lines

Probe (in addition to the A2 lines, audio-a2.md section 8):
```
exynos9810-abox-boot 17c50000.abox: dram firmware (0x1200000) alloc: 18 chunks, iva firmware (0x80000) alloc, vss firmware (0x700000) 7 chunks, vss parameter (0x200000) 2 chunks, fault sink (0x100000) alloc: all private, zeroed
exynos9810-abox-boot 17c50000.abox: own IOMMU domain: DRAM firmware at 0x80000000 (18 chunks), IVA at 0x90000000, chip-id snapshot (RAM) at 0x10000000, VSS firmware (RAM) at 0xa0000000, VSS parameter (RAM) at 0xa1000000; dump/PCM windows not mapped; faulting IOVAs go to a private 1 MiB sink
```
Per boot:
```
audio selftest A2: boot 1: SRAM 34784 + DRAM 2513712 + IVA 57728 bytes copied, ext firmware 7/7
audio selftest A2: boot 1: abox_cpu_enable(1): STATUS=0x1 after N us
exynos9810-abox-boot 17c50000.abox: Calliope is ready to sing (version:XXXX)
audio selftest A2: boot 1: ready to sing after N ms (sysmmu faults 0, sinks 0)
audio selftest A2: boot 1: SFR VERSION=0x..; sending ABOX_RESUME
audio selftest A2: boot 1: ABOX_RESUME ipc acked; DSP runs 1000 ms
audio selftest A2: boot 1: stop: step 1: ABOX_SUSPEND ipc (SRAM mailbox, ABOX GIC SGI, ack poll up to 10 ms)
audio selftest A2: boot 1: stop: step 2: ABOX_SUSPEND ipc acked; poll PMU ABOX_CPU_STANDBY WFI (up to 100 ms)
audio selftest A2: boot 1: ABOX_SUSPEND ipc acked, WFI seen (STANDBY=0x1.......)
audio selftest A2: boot 1: stop: step 3: ABOX CPU off
audio selftest A2: boot 1: stop: PMU ABOX_CPU_OPTION ENABLE_CPU=0, ABOX_CPU_CONFIGURATION LOCAL_PWR_CFG=0, then poll ABOX_CPU_STATUS off (up to 100 ms)
audio selftest A2: boot 1: stop: ABOX CPU reads off (STATUS=0x..): SYSPOWER_CTRL=0 (DRAM request off)
audio selftest A2: boot 1: ABOX CPU off (STATUS=0x..)
```
End:
```
audio selftest A2: end: ABOX GIC interrupt off (Linux side)
audio selftest A2: end: PMU ABOX_CPU_CONFIGURATION LOCAL_PWR_CFG back to 1
exynos9810-abox-boot 17c50000.abox: audio A2: SysMMU kept translating with the A2 domain until the next reset (runtime PM held, buffers kept, system suspend refused)
```
**PASS line:**
```
audio selftest A2: PASS boots=2 version=XXXX boot_ms_max=N faults=0 sinks=0 fw_faults=0 ipc_rx=N dsp=off
```
PASS needs everything A2 needed (audio-a2.md section 8) and `sinks=0`
(implied by `faults=0`).

## 5. Failure signatures

| Line / symptom | Meaning | Next |
|---|---|---|
| `abox_iommu_fault_handler: IOVA X write (fault #1)` + `audio A2: IOVA X (fault #n, ...) is not an A2 window: backed by the private 1 MiB sink (sink #k)`, at the end `SysMMU: N faults, K IOVA(s) backed by the sink; first: ...`, FAIL `faults=N sinks=K ... fails: sysmmu-faults` (or an earlier failure) | the firmware touched an IOVA outside the A2 windows; the access completed into the sink and the DSP went on. Faults should be about equal to sinks (each section once) | record the IOVAs: 0xD0xxxxxx dump, 0x91-0x94xxxxxx PCM buffers, 0xC0xxxxxx/0x10C0xxxx device windows of the firmware MMU, other = layout difference |
| `exynos-sysmmu 17e00000.sysmmu: faults #a..#b: N in the last M ms ...` repeating | faults keep coming (lock contention retries, or a master that faults on new sections all the time) | report the IOVAs |
| `fault #n at IOVA X cannot be backed by the sink (err)` + `asked to hold: SysMMU left blocked ... IRQ masked until the reset`, then `boot N: stop: the SysMMU holds a stalled DSP access: ABOX and ABOX CPU power not touched, the DSP counts as left running`, FAIL `... dsp=LEFT-RUNNING fails: sysmmu-hold`, `SysMMU held blocked since the fault at IOVA X`, then `petting stopped for good` and the watchdog reset ~30 s later | the sink could not resolve the fault (-17 EEXIST: entry not empty, e.g. a fault repeated after the sink was installed; -16 EBUSY 1000 times). Containment: SysMMU blocked, no AP access to the ABOX | report err and IOVA; read pstore after the reset |
| `boot 1: no "ready to sing" within 5000 ms (... sysmmu faults 0, sinks 0)` | the firmware waits for something else: VSS content (zero here), AUD gear, a missing message | read PC/GPRs and the log tail; compare with 2.2 |
| `no "ready to sing" ... sinks K>0` | the firmware touched unmapped IOVAs and did not boot | the sink IOVAs say which window is missing |
| pstore ends right after a `stop: step 1: ABOX_SUSPEND ipc` line | the CPU hung on the ABOX SRAM/GIC write (the fix4 case if it reappears without a SysMMU stall) | report; the AP must not write the ABOX in that state |
| pstore ends after `reading the ABOX CPU registers (SFR)` | hung on an ABOX SFR read | report |
| pstore ends after `PMU ABOX_CPU_OPTION ENABLE_CPU=0 ...` | hung in the PMU sequence | report |
| `exynos-sysmmu 17e00000.sysmmu: disabled (bypass)` | containment failed (must not happen) | report |
| all A2 signatures (audio-a2.md section 9) | unchanged | |

## 6. Risks

- **Sink semantics.** An access the firmware meant for a real device (the
  0xC0xxxxxx/0x10C0xxxx device sections of its MMU) or for a 4.9 buffer
  lands in RAM: writes are absorbed, reads return zeros or what an earlier
  stray write left. The firmware may then take another path; it cannot
  reach anything outside A2's pages. The test still FAILs.
- **New SysMMU IRQ path, not run on hardware.** The sink writes a PTE and
  range-invalidates the TLB with the SysMMU blocked, then unblocks. If the
  replay does not see the new entry, the same fault comes back, now on a
  non-empty entry → hold (blocked, IRQ masked, no ABOX access, watchdog
  reset). The worst case is the hold, not a fault train.
- **Replay model inferred.** That the unblock re-walks the stalled access
  comes from the fix4 timing (one store, 18+ faults); if the hardware
  instead dropped it and the DSP retried, the sink works the same way.
- **The fix4 hang cause is inferred** (stop-path ABOX write behind a
  stalled DSP access). A2b avoids the stalled state (sink) and, if it
  happens anyway (hold), does not touch the ABOX. If the hang was
  something else, the new step logs show where.
- **Held SysMMU** keeps every later ABOX DMA stalled until the reset; the
  CPU no longer touches the ABOX, the CL0 watchdog final stop resets ~30 s
  later. `.shutdown` does not power the ABOX CPU off in that state.
- **GPR dump in the SysMMU IRQ** (fault 1 only): ABOX SFR reads while a
  DSP access is stalled; fix4 did it 4 times without harm.
- **VSS content zero** (not the modem's VSS image): if the firmware needs
  it at boot, `no-ready-to-sing` with `sinks=0`. Nothing reaches the modem.
- **Memory**: 7 + 2 + 1 MiB more, 28.5 MiB + 1 page kept until the reset.
- **Fault report policy** changes only for the A2 SysMMU; the DPU keeps
  its own.
- Not Sol-reviewed yet.

- **Races left**: `a2_bus_suspect()` is checked just before each ABOX
  access, not held across it. A fault that arrives in between is normally
  sunk within one IRQ, so the AP access is only delayed; a hold arriving
  in that window could still leave the AP access stuck (then the CL0
  watchdog / 700 s deadline resets).

## 7. Build and artifacts

Config: `panel-bright-work/ko-audio-a2-fix4/config` (`197e5ff6`),
`olddefconfig` unchanged. `make O=/mnt/ssd/a2b/out ARCH=arm64 LLVM=-18 -j4
Image`, clang 18.1.3, worktree `/mnt/ssd/a2b/src`. `exynos-iommu.c` and
`exynos9810-abox-a2.c` are clean with W=1; the full build has only the
existing bcmdhd warnings (73). A `make Image` re-run on 08fcbd8b9 rebuilt
nothing (same hash). The DT is unchanged (the VSS sizes are driver
constants), so the fix4 DTB is reused.

| Item | Value |
|---|---|
| Image | `/mnt/ssd/a2b/ko-audio-a2b/arch/arm64/boot/Image` `f148d427942e709eadc4a6bd610a9942d9414549252cc39fe8de5a8937029a8b` (08fcbd8b9) |
| config | `197e5ff61b9a4501b3608aaccda928b9915fa8800f0cac7fb650a77a34835eaa` (unchanged) |
| DTB | `exynos9810-crownlte-romram-audio-a2.dtb` `18fb1b412739d4b51b813f60ac4b668c1b56b8094c5c14c0bd77adfd698b2a3d` (unchanged) |
| Pack | gekko `rom-ram/pack-romram-audio-a2b/recovery.img` `8e16187e7e6e54bef51b4c51b1126978fcd053de77e6e2636a1fc82a5742b428` (68149248 bytes, mode 0600: the build-32 ramdisk contains the device MAC addresses; do not publish) |
| loader | `2e07f8b5a38a5a1b493be97543d0f34b3c0329b093f73c0b68d75fe9c739e39b`, shim bbea959 (loader-build.log identical to fix4 apart from the work dir) |
| ramdisk | `rom-ram/build-32/diagnostic-initramfs.cpio.gz` `82771399...` (DEADLINE 600 s) |
| parent / restore | `a8198be0...` / bright RECOVERY `8763860c...` |
| PC copy | `C:\Users\Patrick\tools\trial-romram-20261104\audio-a2b\` (recovery.img, manifest.json, PROVENANCE.txt) |

Same env as `pack-romram-audio-a2-fix4`: only the Image differs. Packed
directly in `rom-ram/pack-romram-audio-a2b` (not /dev/shm); the shim
worktree and shim-out were removed after the loader build. Running it: the
fix4 procedure (audio-a2.md section 7), expected lines in section 4 here.
`pack-romram-audio-a2-fix4` (c61cc4d0) stays on gekko as the reference of
the failed trial; do not run it again.
