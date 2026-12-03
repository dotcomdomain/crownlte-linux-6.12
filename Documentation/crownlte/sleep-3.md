# crownlte 6.12: sleep-3, the screen-on hang of the first hardware trial

Branch `crownlte-sleep-3` from int13 `d25685abe`. Build-only.

## 1. What happened

The trial was eff2-r2: int13 plus eff2 (real s2idle). Its trial DTB includes the int12 display power
trial. The kernel froze inside the trial's first screen on, which was also sleep-2's first run on
hardware. Logs are in `/mnt/ssd/trials/eff2-r2-hw1/`; private device logs, never publish.

| Time (s) | Line | Meaning |
|---|---|---|
| 250.847 | `display power: trial start: ...` | trial work starts |
| 250.882 | `SBoot configuration recorded: ... DPHY PMS 0x0 0x0 0x12 0x29 0x40, MIPI_PHY_CON 0x0` | first screen off records SBoot's state; `MIPI_PHY_CON 0x0` is not the register (section 2) |
| 250.882–251.003 | panel display off 3/3, exit 12/12 | panel asleep |
| 251.003 | `3 SysMMU(s) disabled (bypass, clocks off, IRQ masked) for the power-domain off`, `screen off (trial): domain level, 155985 us, domain off` | pd-dpu off, clean |
| 253.919 | `diag idle #1: registers n/a (DPU domain off)` | lockless diagnostics correctly gated |
| 254.175 | `diag idle #1: in 256 ms FRAME_COUNT 0 -> 0 (+0), TE ...` | from `dpu_hw_frame_count()`, which returns 0 without a read while gated: **no register read** |
| 256.2235–256.2236 | `exynos-sysmmu 160a0000/160b0000/160c0000: power-domain restore #2 ... CTRL 0x4 -> ... readback CTRL=0x5` | screen on: pd-dpu is on, CMU_DPU restored, the BLK_DPU bus answers (SysMMU registers read back) |
| — | (no further display line) | |
| 256.628 | `servicemanager: ...` | last kernel line; other CPUs still ran for ≥ 0.4 s |
| 276.027 | `watchdog: Watchdog detected hard LOCKUP on cpu 7`, `Sending NMI from CPU 6 to CPUs 7` | the buddy detector; no backtrace (no pseudo-NMI), panic, SWRESET, shim bounce |

C2 was quarantined at this boot and c2-big shows off in idle-stats, so C2 is not involved.

eff2 is not involved either:
- It changes cpuidle (s2idle), the MUIC, sx9320 and DTs, nothing on the display path.
- No system suspend was in progress: there are no `PM:` lines between 240 and 257 s, and the phone
  was awake (servicemanager every 0.5 s).

## 2. Root cause

**The D-PHY was programmed while held in reset.**

1. After a pd-dpu power cycle, CAL restores only CMU_DPU: the `dpu_save` list in
   `flexpmu_cal_local_exynos9810.h` covers the BUSP divider, `PLL_CON0_MUX_CLKCMU_DPU_BUS_USER` and
   the QCH controls. **SYSREG_DPU comes back at reset values.**
2. On 4.9 the D-PHY leaves reset only when `_dsim_enable()` calls `dpu_sysreg_set_dphy()`. That
   writes `SEL_RESET_DPHY_MASK(0)` (bit 4) to `DISP_DPU_MIPI_PHY_CON`, offset 0x8 of the
   `samsung,exynos9-disp_ss` window. It does this **before** `phy_power_on()` and any D-PHY access.
3. The 4.9 `disp_ss` node is named `@0x16010000`, but its `reg` is **0x16011000**
   (`reg = <0 369168384 16>`, mapped by `dpu_get_sysreg_addr()`). sleep-2's DT mapped `sysreg` at
   0x16010000. So sleep-2 recorded and replayed `0x16010008`/`0x16010010`, registers of another
   SYSREG page; `MIPI_PHY_CON 0x0` at 250.882 is that wrong register. The real reset select at
   0x16011008 was never written after the power cycle.
4. Right after the SysMMU restore, `dp_dsim_init()` released the PHY isolation, reset the DSIM link,
   and then wrote the D-PHY window (0x16160000: timing, analog, PLL PMS) with the D-PHY still in
   reset. A slave held in reset does not complete the transaction. The CPU stalls on the next
   access that must wait for it, with interrupts unable to be taken, and the buddy detector reports
   a hard lockup about 20 s later. The CPU never returns, so the bounded waits after it (PLL lock,
   LP-11) never get to time out and log. Other CPUs keep printing until they block behind its locks
   (`hw_lock`, `panel_lock`, `commit_lock`) or the stalled interconnect.

**Confidence.** No breadcrumb existed at the time, so the exact stalled access cannot be proven from
these logs. The candidates, ranked:

| # | Candidate | Assessment |
|---|---|---|
| 1 | **D-PHY window access with the D-PHY in reset** (SYSREG_DPU reset select never written) | the first access after the restore to a block whose reset was not released; 4.9 releases it first; the SBoot record proves the real register was never read |
| 2 | Pre-off values written back into `0x16010008`/`0x16010010` (first SYSREG_DPU page, not 4.9 registers) | registers that were readable, rewritten with what they held; unlikely to hang, but not 4.9: removed |
| 3 | CMU_DPU user mux / GATE_DPU not held by any 6.12 driver (4.9 DECON and DSIM hold `aclk` = GATE_DPU) | CAL restores the mux, and the SysMMU readback shows the BLK_DPU bus clocked: unlikely; now held anyway |

Ruled out (concurrent accessors checked):

| Accessor | Why it can't touch DPU registers here |
|---|---|
| diag idle snapshots | gated (lines at 253.9 / 254.2 show "n/a" and the gated 0) |
| TE IRQ | no register access in its handler |
| HWC commit | rejected under `hw_lock`, which the screen on holds (Sol R1-S2/S3 gate and `commit_lock`) |
| mDNIe / brightness / panel recovery | need `panel_lock` and a command window; the screen on holds the lock and the window is refused while off |
| idle-stats | cpuidle accounting only |
| clock fence | lifted at the domain on; there were no clock readers |
| sleep driver | reads DECON through the gate |

## 3. The fix (`drivers/video/fbdev/exynos/dpu_9810/dpu_power.c`, commit `089cc28ad`)

**Screen on, in 4.9 order.** Each block is confirmed by readback before the next step touches it.

| Step | What happens | Readiness set |
|---|---|---|
| `pd-on` | `cal_pd_control(on)`, PMU DPU_STATUS 0xf | PD |
| `clk` | clock fence lifted; `aclk` (GATE_DPU, parent = CMU_DPU user mux, as 4.9 DECON/DSIM runtime resume) enabled; the user mux read back through CAL; only then the register gate opens | CLK |
| `sysmmu` | restore, readback | MMU |
| `te` | TE IRQ enabled | — |
| `dphy-reset-select` | `SEL_RESET_DPHY_MASK(0)` written to `0x16011008` (4.9 `dpu_sysreg_set_dphy()`, exactly that value) and read back | DPHY |
| `phy-isolation` | PMU 0x70c bit 0 released and read back | ISO |
| `dsim-reset`, `dphy-config`, `dphy-pll`, `dsim-config`, `lp11` | the DSIM link and the D-PHY, only now | LINK at LP-11 |
| `decon-init` | as 4.9 `decon_reg_init()`, including `dpu_reg_set_qactive_pll(true)` (TE_QACTIVE_PLL_EN at `0x16011010`); the wrong-page replay is gone | — |
| `windows` | | — |
| `panel-reset` | | — |
| `hs-clock` | | HS |
| `panel-init`, `decon-start`, `first-frame`, `display-on` | | — |

**Refusal instead of a hang.** Each step checks `e9810_dp_step_ok()` from the shared table in
`include/soc/samsung/exynos9810-display-model.h`. A step whose blocks are not confirmed ready is
refused with -EIO and the screen on unwinds. The unwind only touches confirmed blocks: DECON/DSIM
stop needs the domain and clock, the panel off needs the link and HS. If the SysMMUs or the clock
were never confirmed, the domain goes down "raw" (`dp_domain_down_raw()`, which releases a held
clock) without touching them.

**Screen off.** `aclk` is released after the SysMMUs and before the fence and pd off, as 4.9 runtime
suspend does, and readiness is cleared step by step.

**Old DT.** With a `sysreg` window that is not 0x16011000, or no `aclk`, domain level is refused and
the driver keeps the domain on (panel level). That is safe, and the D-PHY is never reset by us.

**DT change** (`exynos9810-crownlte-sleep3.dtsi`, commit `c63fd3e8e`). This is needed because the
register window and the clock come from DT:
- decon_f `sysreg` = `<0x0 0x16011000 0x100>`;
- `clocks = <&clock-controller@15a80000 850>` (GATE_DPU), `clock-names = "aclk"`;
- `samsung,dpu-breadcrumb` pointing to the new page.

The int13 DTS files are untouched: new trial and daily DTS include them plus the dtsi, and the int13
DTBs rebuild **byte-identical** (`6098aca9...`, `fc257bdb...`). Decompiled diffs against int13 show
only:
- the model string;
- `snapshot-after-pstore` 0x8ef000 → 0x8ee000;
- the new `dpu-breadcrumb@ff606000` node;
- the decon_f `reg`/`clocks`/`clock-names`/`samsung,dpu-breadcrumb`;
- phandle renumbering caused by the new node.

## 4. Breadcrumbs: format and how to read them

**Two channels**, both written **before** each step's first register access:

1. **Reserved-RAM ring** (`dpu_breadcrumb.c`, commit `c5d542163`). This is a 4 KB no-map page at
   **0xff606000**, the page before the C2 quarantine page. It is carved off the end of
   `snapshot-after-pstore`, the last pages of the 4.9 exynos-snapshot carve-out where 4.9 places
   nothing. It is mapped write-combining, and every record is followed by a store barrier (dsb st),
   so it is in DRAM before the access and survives a bus hang, the watchdog panic and the SWRESET.

   ```
   page: u32 magic 0x44504243 ("DPBC"), version 1, boot id, head (records this boot),
         check = magic^version^boot^64, pad[3], then 64 records:
   record (24 B): u32 magic, u32 boot, u16 step, u8 cpu, u8 seq (record number & 0xff),
                  u32 arg, u64 ns (local_clock(), the printk timestamp base)
   ```

   At the next boot of this kernel, `dpu_power_init()` prints the previous boot's ring, then starts a
   new one with boot id + 1:
   ```
   display breadcrumbs: previous boot (id N): H steps (K kept), the last <step> (arg 0x..) at T s on cpu C: <verdict>
   display breadcrumb #i: T s cpu C <step> arg 0x..        (the last 16, oldest first)
   ```
   The verdict is `the sequence had ended` when the last record is `on-done`, `off-done`, `on-FAIL`
   or `off-FAIL`. Otherwise it is **`the boot ENDED INSIDE THIS STEP (hang or reset during its
   register access)`**, which names the step whose access hung.

2. **Console line** before each step, rate-limited to 60 per 10 s (one screen on is about 20
   steps):
   ```
   display power: step <name> (ready 0x.., arg 0x..)
   ```
   pstore's console ramoops keeps it across the reset. This is the `pmsg-early.txt` channel, read
   from 4.9 after the shim bounce (`/sys/fs/pstore/console-ramoops-0`). The last
   `display power: step` line is the step reached.

**Step names, in order:**
- Screen on: `on-start`, `pd-on`, `clk`, `sysmmu`, `te`, `dphy-reset-select`, `phy-isolation`,
  `dsim-reset`, `dphy-config`, `dphy-pll`, `dsim-config`, `lp11`, `decon-init`, `windows`,
  `panel-reset`, `hs-clock`, `panel-init`, `decon-start`, `first-frame`, `display-on`, then `on-done`
  or `on-FAIL` (arg = errno), with `unwind` (arg = undo mask) on failure.
- Screen off: `off-start`, `off-decon`, `off-panel`, `off-dsim`, `off-isolation`, `off-dma-idle`,
  `off-sysmmu`, `off-clk`, `pd-off`, then `off-done` or `off-FAIL`.
- R1: `recover-clk` (arg = readiness) appears only after a failed domain off or on, when the domain
  is found powered without a confirmed clock (section 9). It is numbered after `off-FAIL`, so a
  sleep-3 boot's ring still decodes.
- A refused step logs `display power: step <name> REFUSED: needs 0x.., confirmed ready 0x..`.
  The readiness bits are PD 0x1, CLK 0x2, MMU 0x4, DPHY 0x8, ISO 0x10, LINK 0x20, HS 0x40.

**Caveat.** The RAM page survives a reset straight back into 6.12. Whether it survives a 4.9 session
in between (the shim bounces to Lineage) is not proven: the C2 page next to it reported "no valid
record" at this very boot. The pstore console line is the channel proven to survive that path.

## 5. Model (`tools/testing/crownlte/display-model-test.c`, commit `65b8981cf`)

`run_sleep3()` checks:
- the kernel's screen-on and screen-off step order meets every prerequisite in the shared table;
- **the sleep-2 order** (D-PHY programmed with no confirmed reset select) **is refused at the first
  D-PHY-dependent step**;
- a SysMMU, DECON, D-PHY or panel step before its block is refused;
- with random readback failures (20000 runs), no step and no unwind action touches a block that is
  not ready.

Result: `display-model-test: 3338257 checks, 0 failures`.

## 6. Build, tests, artifacts

- **W=1:** clean on `drivers/video/fbdev/exynos/dpu_9810/` (including the new `dpu_breadcrumb.c`),
  `sec_ts_y771.o` and `exynos9810-sleep.o`, which covers every includer of the changed model header.
- **Full Image:** EXIT 0; the only warnings are the pre-existing vendor `bcmdhd_101_16` ones.
- **int13 host test set:** every test rc 0. e9810-sleep 139/0, display-model 3338257/0, panel-brt
  198/0, sec-nfc-bl, audio model with all mutations caught, typec model. gen_mdnie shows the same
  comment-only difference as int13.

Artifacts are listed in the next section (filled in by the artifacts commit).

## 7. What the owner sees in the trial

Same as the int13 trial, including the display power trial at 242 s.
- **If the screen on works now:** `display power: step ...` lines for every step, then
  `screen on (trial)` and the trial PASS lines.
- **If a step's prerequisite cannot be confirmed:** that step's `REFUSED` line, an unwind, and a
  dark screen with retries. No hang.
- **If it still hangs:** the last `display power: step` line in pstore, and at the next 6.12 boot the
  breadcrumb report, name the access.

## 8. Commits and artifacts (packed at `985dac9ec`)

| Commit | What |
|---|---|
| `65b8981cf` | model: steps, prerequisites, the ordering test |
| `c5d542163` | reserved-RAM breadcrumbs |
| `089cc28ad` | the fix (DPHY reset select, aclk, readiness gate, step lines) |
| `c63fd3e8e` | sleep-3 dtsi, trial and daily DTS |
| `985dac9ec` | this document |

| Artifact | sha256 |
|---|---|
| Image (`/mnt/ssd/sleep3/ko`) | `795c741e39aa0cc69afdd3ec78bd54581f876fd9ab7121b88ebb271910731a98` |
| config (`crownlte-int13.config`, unchanged) | `00f766de91941537471f1a693fab9605bfa29d127ab31663c3aa9d89b1cfed87` |
| DTB trial `exynos9810-crownlte-romram-v23a-sleep3` | `fc2943be00405614a79830cef849eb9ebc95a8a2d8242db49321efc86f665b16` |
| DTB daily `exynos9810-crownlte-sleep3` (not packed) | `4d37e40cffc0ee5003dae10b1e621eb3325e1c7d39960c4b35be4f29fac34456` |
| int13 DTBs rebuilt here | byte-identical: trial `6098aca9...`, daily `fc257bdb...` |
| gekko `rom-ram/pack-romram-sleep3/recovery.img` (68149248 bytes) | `040cdff9a6c248ef293f22e693ab5d3dd56776705d3f96c3fde250125d08c7f4` |
| `manifest.json` | `d2b216596280332f557d6693c44f156c27bfa6a9084f191622fd0fbb1a6f2efd` |

The pack used shim `bbea959`, ramdisk build-37 `8c6bdaee...`, loader `5f9fb477`, parent `a8198be0`
and restore RECOVERY `8763860c`. Packer: `/mnt/ssd/sleep3/pack-sleep3.sh`. Copy with `SHA256SUMS`
and `PROVENANCE.txt`: `C:\Users\Patrick\tools\trial-romram-20261104\sleep3\`. It contains
device data, so do not publish it.

## 9. R1 (Sol R1 = CHANGES on `a0c38f398`)

**Hardware, sleep3 pack (confirms S1).** At 0.214 s:
`error -5: display power: aclk (GATE_DPU / user mux) not confirmed at probe`, then
`display power control disabled: -5`. That trial therefore never exercised display power control.
The breadcrumb page works at first use: `no record of a previous boot in the page (first use, or
overwritten)`, then `64-step ring at 0xff606000 (boot id 1)`.

**Second repro of the hang (i13fix-hw1: int13 + battery/NFC fixes, sleep-2 display code).**
1. Android blanks at 91.3 s: `screen off (blank): domain level ... domain off`. The domain stays off.
2. The trial starts at 250.9 s.
3. At 255.97 s comes `power-domain restore #2` on all three SysMMUs (readback CTRL=0x5).
4. The serial kmsg ends there.
5. pmsg shows the hard-lockup NMI at 264.0 s and the panic at 274.0 s.

So the hang hits the first screen on after any domain-level screen off (every power-key wake), on
the first accesses after the SysMMU restore. That is the D-PHY window in the sleep-2 order. Only
the r1 trial on hardware can confirm the D-PHY theory; the breadcrumbs and step lines name the
last step reached.

### 9.1 Ledger

| Item | Where (R1 tree) | Fix | Verified by |
|---|---|---|---|
| **S1** [blocker] the aclk confirmation always failed | `drivers/soc/samsung/cal-if/cal-clk-status.c:38` (moved from `cal-if.c`, `Makefile`) | `cal_clk_is_enabled()` read back gates, QCHs and PLLs only, so every mux read 0 and `dp_clk_on()` (`dpu_power.c:833`) always returned -EIO. A user mux now reads enabled when its select field (PLL_CON0 MUX_SEL, CMU_DPU+0x100 bit 4) is 1 and its status field (BUSY, bit 7) is 0. These are the fields 4.9 `ra_set_div_mux()` writes and then waits on when a user mux is enabled. Other muxes still read 0, as before. | `tools/testing/crownlte/cal-clk-status-test.sh`: compiles the **real** file against the real CAL headers. Field positions come from the real SFR tables (what `ra_init()` puts into the node). The chain DT aclk 850 = GATE_DPU, parent UMUX_CLKCMU_DPU_BUS = CAL MUX_CLKCMU_DPU_BUS_USER is checked first. 200022 checks, 0 failures: 4.9 enable/disable writes, BUSY, 200000 random PLL_CON0 values, plus gate/QCH/PLL/gate-vclk paths. Mutants caught: the sleep-3 code (49696 failures), BUSY ignored, select ignored. |
| S1 side effects (checked) | `clk-exynos9810-composite.c:1430,1873` | The user muxes now read 1. `clk_disable_unused()` cannot switch them to OSC, because every composite carries `CLK_IGNORE_UNUSED`. The pd fence now records the real UMUX state. `dpu_power.c` is the only `__clk_is_enabled()` user. | code read |
| S1 follow-on: probe released aclk | `dpu_power.c:1793` | When the readback failed, probe called `clk_disable_unprepare()`. Unless another consumer held it, that switched the CMU_DPU user mux to OSC under the display SBoot left scanning out. Probe now keeps the reference whatever the readback says (4.9 runtime-active state) and still disables display power control on a failure. | code read; W=1 |
| **S2** [blocker] failed domain off with a failed clock | `dpu_power.c:858` `dp_recover_clk()`, `:927` | New `dp_recover_clk()`: the fence is lifted only for aclk on plus the readback, and the register gate opens only after a confirmed clock. On a failure the fence goes back, the gate stays shut and `E9810_RDY_CLK` stays clear. The failed-domain-off path restores the SysMMUs only after a confirmed clock (a `sysmmu` step, needs BLK); otherwise they stay off. | model (below) |
| **S2** retries entered `dp_off()` and wrote DECON first | `dpu_power.c:1026`; `exynos9810-display-model.h:341` `e9810_dp_off_ready()`, `:249` `E9810_ST_RECOVER_CLK` | `dp_off()` takes as ready only what readbacks confirmed (all at screen on or panel level, else plus PD). Without CLK it runs `recover-clk` before the trigger mask (the first DECON write). If that fails: PHY isolation (PMU only), TE IRQ off, then the raw domain off (pd only, no BLK_DPU access). DECON is not running there, because the clock is only lost after the DECON stop and DMA idle check, or before any DECON start. | `display-model-test.c:947` `run_sleep3_r1()`: a mirror of `dp_off/dp_on/dp_domain/dp_domain_down_raw/dp_recover_clk` with persistent faults (pd off, pd on, clock readback, SysMMU restore). Hardware is tracked apart from `ready`. Checked at every access and after every call: no BLK_DPU access without power and clock; gate open only then; fence lifted only on a powered domain and never across a readback; CLK only with one aclk reference; SysMMU confirmed only when programmed. Directed cases A-D, 3000 random runs, recovery to a working screen once the faults stop. Mutants **caught**: 1 = the sleep-3 failed-domain-off path, 2 = the sleep-3 `dp_off()` entry. |
| **S3** [nit] `dphy_resetn` | `dpu_power.c:474`, `:521`, `:555` | `dp_dphy_resetn()` is 4.9 `dsim_reg_dphy_resetn()` literally (`dpu_9810/dsim_reg.c:350`): `val = en ? 1 : 0` under mask BIT(16), unshifted. So bit 16 is written **0** at both 4.9 `_dsim_enable()` calls (`dsim_drv.c:800` before the software reset, `:810` "Release DPHY reset"). `dsim_reg_dphy_reset()`, the only writer of a 1, has no caller. sleep-3 set bit 16 until after the PLL lock and the lanes. | 4.9 source read; W=1 |

### 9.2 Open hardware checks (answered by the sleep3-r1 trial, section 10.1)

- **SBoot use of 0xff606000.** The page sits in the 4.9 exynos-snapshot carve-out. Sol confirmed it
  does not overlap any 4.9 snapshot item (log_kevents ends at 0xff518000). The sleep3 boot's header
  (boot id 1) was still valid at the r1 boot, after the 4.9 boots and an i13fix boot in between.
  So neither SBoot nor those boots overwrote the page on the paths seen.
- **Survival through a 4.9 boot:** observed (same evidence). Section 4's caveat is answered for
  these paths; the pstore console line stays the second channel.

### 9.3 What the r1 trial should show

- At probe: no `aclk ... not confirmed` error. Display power control is enabled at the domain level
  (the trial at 242 s runs).
- The screen off/on step lines as in section 7. `recover-clk` appears only after a failed domain off
  or on.
- If the user mux really does not read back: `CMU_DPU clock ... not confirmed on a powered domain`,
  and the domain goes off with no BLK_DPU access (dark screen, retried), not a hang.

### 9.4 Build and tests

- **W=1:** 0 warnings on `drivers/video/fbdev/exynos/dpu_9810/` (every includer of the model header
  there), `sec_ts_y771.o` and the new `cal-clk-status.o`. `cal-if.c` has a pre-existing vendor W=1
  error (`cal_dfs_set_rate_restore`, no prototype) that R1 does not touch; it builds without W=1.
- **Full Image:** EXIT 0; the only warnings are the vendor `bcmdhd_101_16` ones.
- **DTBs:** no DT change. int13 and sleep3, trial and daily, rebuild byte-identical (`6098aca9`,
  `fc257bdb`, `fc2943be`, `4d37e40c`).
- **Host tests:** the int13 set plus `cal-clk-status-test.sh`; results in section 9.5.

### 9.5 R1 commits, tests, artifacts (packed at `7a2b3d6c1`)

| Commit | What |
|---|---|
| `13ec37fdb` | S1: CAL user-mux readback, host unit test of the real file |
| `7ecb848b9` | S3: DSIM DPHY reset bit exactly as 4.9 |
| `2dbbf74f1` | model: `recover-clk`, `dp_off()` entry readiness, R1 recovery model |
| `ca6a3d9f3` | S2: no BLK_DPU access before a confirmed clock after a failure; probe keeps aclk |
| `7a2b3d6c1` | section 9 (ledger) |

Host tests (`/mnt/ssd/sleep3/tests-r1.sh`), every one rc 0:
- cal-clk-status 200022/0; display-model 3341273/0; e9810-sleep 139/0; panel-brt 198/0;
  sec-nfc-bl 52534941/0;
- eint 102/0, shub-tlf, shub-s3, loglimit, rail-outcome;
- audio-pm model with all 6 mutations caught, a5b r2/r3, typec model 20000 storms;
- gen_mdnie: the same comment-only difference as int13.

| Artifact | sha256 |
|---|---|
| Image (`/mnt/ssd/sleep3/ko-r1`) | `4948ab10a428bb4d6443774f62454388b6e66bc6a74065f89f2ff7da96d6c48a` |
| config (`crownlte-int13.config`, unchanged) | `00f766de91941537471f1a693fab9605bfa29d127ab31663c3aa9d89b1cfed87` |
| DTB trial `exynos9810-crownlte-romram-v23a-sleep3` (unchanged) | `fc2943be00405614a79830cef849eb9ebc95a8a2d8242db49321efc86f665b16` |
| DTB daily `exynos9810-crownlte-sleep3` (unchanged, not packed) | `4d37e40cffc0ee5003dae10b1e621eb3325e1c7d39960c4b35be4f29fac34456` |
| gekko `rom-ram/pack-romram-sleep3-r1/recovery.img` (68149248 bytes) | `ab4bbb835a3b30097591f52f8b2f67ba2c92dd9a7dc9a16533ae2d9b228e113e` |
| `manifest.json` | `2e51cbdb191445825b8fbf0d952e29a3940972da84e7b3cbaf0d29b16fa8a8c2` |

The pack uses shim `bbea959`, ramdisk build-37 `8c6bdaee...`, loader `efbb81bb`, parent `a8198be0`
and restore RECOVERY `8763860c`. Against the sleep3 manifest, only the Image, loader, recovery,
source, purpose and build dir differ. Packer: `/mnt/ssd/sleep3/pack-sleep3-r1.sh`; this was the
first pack of r1, its shim worktree is live, and the prune dry-run is empty. Copy with `SHA256SUMS`
(verified) and `PROVENANCE.txt`: `C:\Users\Patrick\tools\trial-romram-20261104\sleep3-r1\`. It
contains device data, so do not publish it.

## 10. R2 (sleep3-r1 hardware PASS; Sol R2 = CHANGES on `c2426e0ef`)

### 10.1 Hardware: sleep3-r1 passes

- **Probe:** no `aclk ... not confirmed` line; display power control is enabled at the domain level
  (R1-S1 works on hardware).
- **Trial** (start 250.85 s):
  - `trial 1 screen off/on: PASS (... off 156303 us, on 63739 us ...)` at 256.29 s;
  - `trial 2 suspend/resume with the screen off: PASS (... on 63342 us ...)` at 266.78 s;
  - `trial done: 2 PASS 0 FAIL`.
- **After the trial:** RDDPM 0x9c, touch SENSE_ON. The boot ran clean to the 600 s PID1 deadline,
  with no lockup and no WARN.
- **D-PHY reset select: confirmed in practice.** The same screen on, the first after a domain-level
  screen off, hung twice with the sleep-2 order (eff2-r2-hw1, i13fix-hw1, right after the SysMMU
  restore). It now passes with the reset select written to 0x16011008 and read back before any
  D-PHY access.
- **Breadcrumbs:** `previous boot (id 1) wrote no step`, then the ring at 0xff606000 with boot id 2.
  Id 1 was the sleep3 boot, where display power control was disabled (R1-S1), so it wrote no step.
  Its header survived the 4.9 boots and an i13fix boot in between, which answers section 9.2.

### 10.2 Ledger

| Item | Where (R2 tree) | Fix | Verified by |
|---|---|---|---|
| **S4** [should] early screen-on failure touched DSIM | `dpu_power.c:525` (`dp_dsim_init()`), `:1314` (`dp_on()`) | Before R2, `done \|= E9810_DP_DSIM` came before `dp_dsim_init()`. If the reset select or isolation readback then failed, the unwind (gated on PD+CLK only) ran `dp_dsim_stop()`: DSIM writes and DPHY_STATUS polls with the D-PHY possibly in reset. R2 sets the DSIM bit inside `dp_dsim_init()`, at the DSIM reset step: the first DSIM access, after both readbacks. | model (below) |
| S4: DSIM cleanup needs a confirmed PHY | `exynos9810-display-model.h:309` (`off-dsim` needs `E9810_RDY_PHY`); `dpu_power.c:1204` (unwind filter), `:1133` (`dp_off()`, also the retry teardown) | Every DSIM stop needs the reset select and the isolation release confirmed. Without them the DSIM has not been touched since the domain came on: `dp_off()` skips the stop (not an error) and the unwind drops it. | model; W=1 |
| S4: isolate via the PMU, domain off with no DSIM access | `exynos9810-display-model.h:70` | At the domain level, the unwind always isolates the PHY through the always-on PMU (0x70c), not only when the DSIM bit is set. This covers an isolation release that was attempted but not read back. The domain then goes off (full or raw, by SysMMU readiness), with no DSIM access. | model |
| S4 model | `display-model-test.c:608` (`s3_unwind_bad()`), `:649` (`s3_fail_at()`), `:717` | For each screen-on failure point, and specifically reset-select and isolation readback failures, the unwind is checked: no DSIM stop without `E9810_RDY_PHY`, PHY isolated, domain off allowed. 20000 random failure runs. **The old order is caught** (DSIM bit at the reset select, DSIM stop on PD+CLK): at the reset-select failure, at the isolation failure, and over the failure points. `off-dsim` refuses BLK+MMU(+DPHY) and accepts PHY. | `display-model-test: 3295438 checks, 0 failures` (fewer checks than R1 only because the unwind check is now one CHECK per call) |
| DECON/windows order (Sol note) | `dpu_power.c:1320` (comment) | **Not changed.** R2 sets up DECON (`decon-init`: TE_QACTIVE, DECON/DSC/DMA common) and the windows after LP-11, before the panel reset and sleep out. 4.9 runs `decon_reg_init()` after the panel `sleepout` (`_decon_enable()`: `decon_set_out_sd_state()` first) and programs the windows at the first update. In both, DECON is enabled only at `decon-start`, after the panel init, so no frame is fetched or sent earlier. This order passed on hardware (10.1). Per the owner, it changes only for a concrete bug. | 4.9 source read; sleep3-r1 hardware |

### 10.3 R2 commits, tests, artifacts (packed at `5f9a82316`)

| Commit | What |
|---|---|
| `6d5f16b6e` | model: `off-dsim` needs a confirmed PHY, PMU isolation in every domain-level unwind, S4 fault cases and the old-order mutant |
| `f22f2f4a7` | S4: DSIM bit at the first DSIM access, no DSIM cleanup without a confirmed PHY; DECON/windows order documented |
| `5f9a82316` | section 10 (r1 hardware PASS, S4 ledger) |

- **Build:** W=1 0 warnings on `drivers/video/fbdev/exynos/dpu_9810/` and `sec_ts_y771.o`. Full
  Image EXIT 0 (vendor `bcmdhd_101_16` warnings only), and a re-make compiles nothing. DTBs
  byte-identical (int13 and sleep3, trial and daily).
- **Host tests** (`/mnt/ssd/sleep3/tests-r2.sh`): every test rc 0. display-model 3295438/0,
  cal-clk-status 200022/0, the rest as in 9.5.

| Artifact | sha256 |
|---|---|
| Image (`/mnt/ssd/sleep3/ko-r2`) | `73f1ec962325ae4bfa423eddb75a9cc702518937b151e18e16e4acfee5d51a17` |
| config (`crownlte-int13.config`, unchanged) | `00f766de91941537471f1a693fab9605bfa29d127ab31663c3aa9d89b1cfed87` |
| DTB trial `exynos9810-crownlte-romram-v23a-sleep3` (unchanged) | `fc2943be00405614a79830cef849eb9ebc95a8a2d8242db49321efc86f665b16` |
| gekko `rom-ram/pack-romram-sleep3-r2/recovery.img` (68149248 bytes) | `8efa331b314cb1ce0298736cf9872fc7fa451b1a1bcb7064d03266777dd707f4` |
| `manifest.json` | `00784301357da2a322a46874fe460115881f46309935f3c9e4a4b7e6fe302a97` |

The pack uses shim `bbea959`, ramdisk build-37, loader `7c106515`, parent `a8198be0` and restore
RECOVERY `8763860c`. Against sleep3-r1, only the Image, loader, recovery, source, purpose and build
dir differ. Packer: `/mnt/ssd/sleep3/pack-sleep3-r2.sh`; this was the first pack of r2, and the
shim prune dry-run is empty. Copy with `SHA256SUMS` (verified) and `PROVENANCE.txt`:
`C:\Users\Patrick\tools\trial-romram-20261104\sleep3-r2\`. It contains device data, so do not
publish it.

## 11. R3 (Sol R3 = CHANGES on `b06e5f1e5`): readiness kept true across retries

Sol found that the S4 guard (`off-dsim` needs `E9810_RDY_PHY`) could accept stale readiness. After
a partial screen on, `dp_unwind()` stopped the DSIM and isolated the PHY but left ISO, LINK and HS
set. If the domain teardown then failed and the clock stayed (or was recovered), the retried
`dp_off()` passed the guard and wrote the DSIM and polled DPHY_STATUS with the PHY isolated.

R3 applies one rule: **every action clears the readiness bits it invalidates, and the model checks
after every step that no bit claims a state the hardware is not in.**

### 11.1 Audit of every isolation, stop and power-off (R3 tree)

| Site | Invalidates | R3 |
|---|---|---|
| `dp_phy_isolate()` `dpu_power.c:454`: the one PMU isolation, used by `dp_off()` (both paths) and by the unwind | ISO, LINK, HS | Cleared, also when the PMU write fails (state unknown). **The unwind used to clear nothing (Sol's case).** |
| `dp_dsim_stop()` `:466`: screen off and unwind | LINK, HS | Cleared at the first DSIM write (`:471`), also on a timeout |
| `dp_dsim_init()` `:536`: a retried screen on redoing the sequence on a domain that stayed on | DPHY, ISO, LINK, HS (earlier confirmations) | Cleared before the reset-select write; each bit returns only with its own readback. **Found by the new model:** a failed reset-select readback on a retried screen on kept DPHY from the earlier attempt (715 model failures before the fix). |
| `dp_clk_put()` `:851`: every aclk release | CLK | Cleared; the reference is tracked in `aclk_held` (`:230`) apart from the CLK readback |
| `dp_pd_off_settle()` `:865`: `dp_domain_down_raw()` and the failed `dp_domain(off)` (`:1003`) | everything | `cal_pd_control(off)` can fail and still power the domain off (PMU DPU_STATUS not 0xf): then `ready = 0` |
| `dp_off()`, domain found off (`:1099`) | everything, plus the readers and the clock fence | `ready = 0`, register gate shut, and `exynos9810_clk_pd_fence_lost()` (`clk-exynos9810-composite.c:1461`), a fence that reads no CMU (the domain is unpowered) and records the block's clocks as off. A held aclk reference is kept, never dropped on an unpowered CMU, and the next `dp_clk_on()` reuses it (never a second one). This is reachable only if something other than this driver powers the domain off. |
| System sleep with the domain left on | everything (SYS_SLEEP can power-cycle it) | `dp_suspend()` (`:1680`) now aborts the suspend whenever the screen off left the domain on, not only when DMA was busy. The sleep driver allows SYS_SLEEP because this driver promises to power the domain off (`deep_capable == 2`). The wakeup source holds further attempts off until the retry (`e9810_dp_hold_suspend()`, `:1589`; `exynos9810-display-model.h:133,144`). |
| SysMMU off, domain on/off success, panel level | MMU / everything / - | Already correct (MMU cleared at the SysMMU off; `ready = 0` after a domain off; panel level never cycles the domain). The panel-level screen on reopens the register gate if a found-off domain is back. |

### 11.2 Model

`display-model-test.c:788` replaces the R1 recovery model with a readiness-versus-hardware model:
- **Tracked apart from `ready`:** power, user mux, SysMMUs, SYSREG reset select, PMU isolation,
  DSIM link, HS, aclk reference, fence, gate.
- **Mirrored:** `dp_off/dp_on/dp_unwind/dp_domain/dp_domain_down_raw/dp_recover_clk/dp_phy_isolate/dp_dsim_stop`.
- **Persistent faults:** domain off failing, or failing yet powering off; domain on failing; user
  mux, SysMMU restore, reset-select and isolation readbacks; link and late panel-init failures; an
  external power-off.
- **Checked at every step and after every call:**
  - no PD, CLK (with exactly one held reference), MMU, DPHY, ISO, LINK or HS bit without that
    hardware state;
  - no BLK_DPU access without power and clock;
  - no DSIM access with the D-PHY in reset or the PHY isolated;
  - the gate open and the fence lifted only on a powered domain with its clock.
- **Cases** A-D (R1) plus:
  - E (Sol's): late screen-on failure, failed teardown, retried off: no DSIM access;
  - F: failed-but-effective power-off;
  - G: found off with aclk held: reference reused;
  - H: reset-select and isolation failures.
- **Random runs:** 4000, with a working screen once the faults stop.
- **Mutants caught:** 1 and 2 (sleep-3), 3 (the R2 unwind without the clears, Sol's), 4 (no settle),
  5 (stale DPHY/ISO on a retried screen on).

The sleep-2 model now checks that a system sleep never proceeds with the domain on
(`:365`). Result: `display-model-test: 3383196 checks, 0 failures`.

### 11.3 Ledger

| Item | Fix | Verified by |
|---|---|---|
| **S4** (R3) stale PHY readiness after the unwind | `dp_phy_isolate()` / `dp_dsim_stop()` clear ISO/LINK/HS and LINK/HS, used by the unwind as by `dp_off()` | model case E; mutant 3 caught |
| Audit: retried screen on kept DPHY/ISO | cleared before the sequence is redone | model (found it); mutant 5 caught |
| Audit: failed but effective power-off | `dp_pd_off_settle()` | model case F; mutant 4 caught |
| Audit: system sleep with the domain left on | suspend aborted, wakeup source held | sleep-2 model (abort, hold, no sleep with the domain on) |
| Audit: domain found off | `ready = 0`, gate shut, `exynos9810_clk_pd_fence_lost()`, aclk reference tracked and reused | model case G |

### 11.4 R3 commits, tests, artifacts (packed at `d9d6eaca1`)

| Commit | What |
|---|---|
| `9442a1616` | clk: `exynos9810_clk_pd_fence_lost()` |
| `be69eeef9` | model: readiness versus hardware, suspend abort/hold helpers |
| `770439ef9` | `dpu_power.c`: every action clears what it invalidates; found-off handling; suspend abort |
| `d9d6eaca1` | section 11 (audit, ledger) |

- **Build:** W=1 0 warnings on `drivers/video/fbdev/exynos/dpu_9810/`, `sec_ts_y771.o`,
  `clk-exynos9810-composite.o` and `clk-exynos9810-legacy.o`. Full Image EXIT 0 (vendor
  `bcmdhd_101_16` warnings only), and a re-make compiles nothing. DTBs byte-identical.
- **Host tests** (`/mnt/ssd/sleep3/tests-r3.sh`): every test rc 0. display-model 3383196/0, the
  rest as in 9.5.
- **Success path:** the same register accesses as r1, which passed on hardware. R2 and R3 change
  bookkeeping, failure handling and the suspend abort.

| Artifact | sha256 |
|---|---|
| Image (`/mnt/ssd/sleep3/ko-r3`) | `10557e6aca98c274b60a5c0547eda5c4059ec8ee05f26cb1848cd9ee3724808e` |
| config (`crownlte-int13.config`, unchanged) | `00f766de91941537471f1a693fab9605bfa29d127ab31663c3aa9d89b1cfed87` |
| DTB trial `exynos9810-crownlte-romram-v23a-sleep3` (unchanged) | `fc2943be00405614a79830cef849eb9ebc95a8a2d8242db49321efc86f665b16` |
| gekko `rom-ram/pack-romram-sleep3-r3/recovery.img` (68149248 bytes) | `968cf9210e06ef148e1f895c3775323b9b891a458b0630226039564b896c2e63` |
| `manifest.json` | `91928e6865e27e74dd29b752ec8f746935089f81b0a8770d70268792db959aac` |

The pack uses shim `bbea959`, ramdisk build-37, loader `a4826a44`, parent `a8198be0` and restore
RECOVERY `8763860c`. Against sleep3-r2, only the Image, loader, recovery, source, purpose and build
dir differ. Packer: `/mnt/ssd/sleep3/pack-sleep3-r3.sh`; this was the first pack of r3, and the
shim prune dry-run is empty. Copy with `SHA256SUMS` (verified) and `PROVENANCE.txt`:
`C:\Users\Patrick\tools\trial-romram-20261104\sleep3-r3\`. It contains device data, so do not
publish it.

## 12. R4 (Sol R4 = CHANGES on `2063883c1`): sleep wins over a stuck display domain

**Sol R4-S6 (policy).** If the domain off kept failing, the phone never slept:
- the retries are unlimited, and the backoff stops growing at 300 s;
- every failure renewed the wakeup source;
- s2idle did not help, because `dp_suspend()` refused it too while the domain was on.

The owner's policy is the same as hw6 touch: sleep wins over a single failing subsystem, so bounded
refusal, then a fallback.

### 12.1 Design

- **Bound:** `E9810_DP_STUCK_REFUSALS = 2` (`exynos9810-display-model.h:143`), the same as hw6.
  A domain stuck on (domain off failing, or DMA not idle) refuses at most 2 system suspends in a row.
- **Fallback:**
  - The second refusal enters it (`dpu_power.c:1752`, logged once as `suspend FALLBACK: ...`).
  - The sleep driver then vetoes deep with a new veto **`display-domain-on`**
    (`exynos9810-sleep.h:57`, `exynos9810-sleep.c:147`). Its arbiter asks
    `exynos9810_dpu_domain_fallback()` (`decon_drv.c:4209`) before anything suspends.
  - The s2idle it picks then goes ahead with the domain on (`e9810_dp_suspend_abort()`, `:151`;
    `dp_suspend()` checks `pm_suspend_target_state`).
  - A deep request with the domain on is still refused, so SYS_SLEEP never power-cycles it behind
    its readiness.
- **Safety across s2idle:**
  - s2idle keeps every domain powered, so the readiness bits and the aclk reference stay true.
  - The screen off got as far as its confirmed steps (panel asleep, DECON stopped, DSIM stopped,
    PHY isolated).
  - SysMMUs: with DMA idle they bypass and are restored as before. With DMA not idle they now keep
    translating across s2idle: no bypass and no register access, and the matching resume restores
    nothing (`exynos-iommu.c:398,1303`). For a deep request the R3-S1 refusal stands.
  - Nothing runs between an accepted suspend and its resume. `sys_suspended` (`dpu_power.c:1607,1646`)
    parks the retry work and arms nothing, because timers fire during s2idle and the domain may be
    on. The resume re-arms with the kept deadline.
- **The wakeup hold** (found by the model while building this). R3 renewed it after every failed
  retry, so the suspend attempts never even reached `dp_suspend()` and no refusal could be counted.
  Now a stuck domain holds only from a refusal to the retry that answers it (`stuck_hold`, `:1747`,
  cleared by the retry at `:1652`; `e9810_dp_hold_suspend()`, `:172`). That allows at most one
  refusal per retry interval (no spinning). In the fallback there is no hold at all, while the
  domain off keeps retrying on the normal backoff. The calibration hold (screen still lit) is
  unchanged.
- **End:** the next successful screen off or on clears the count and the fallback
  (`dp_fallback_clear()`, `:859`, logged `suspend fallback ENDED`).
- **Visibility:**
  - `/sys/.../display_power_fallback` (`decon_drv.c:2007`, `dpu_power.c:1844`):
    `<0|1> stuck_refusals n of 2 since_ms … entered … fallback_sleeps … domain on|off`;
  - the same counters at the end of `display_power`;
  - each fallback sleep is logged, rate-limited;
  - the sleep driver's `vetoes_now` and `veto_counts` show `display-domain-on`.

### 12.2 Model

- **`sys_suspend_attempt()`** (`display-model-test.c:338`) mirrors one attempt: arbiter, then
  `dp_suspend()`, the SysMMU, the sleep, the resume. It checks:
  - no deep sleep with the domain on, and s2idle with the domain on only in the fallback;
  - DMA outstanding only with translation;
  - never more refusals than the bound;
  - every abort before the fallback holds the wakeup source; no spinning.
- **`stuck_scenario()` / `run_fallback()`** (`:408`, `:437`), for a persistent fault (domain off
  failing, and DMA never idle):
  - a sleep within 3 attempts;
  - every later attempt sleeps;
  - the next successful screen off ends the fallback.
- **Mutants caught:** no bound (never sleeps); the R3 hold renewed by every retry (never sleeps).
- **Result:** `display-model-test: 3569587 checks, 0 failures`; `e9810-sleep-test` 142/0 (the new
  veto: appended, alone when only the display falls back).

### 12.3 Ledger

| Item | Fix | Verified by |
|---|---|---|
| **S6** [should] a stuck domain kept the phone awake forever | bounded refusal (2), then the `display-domain-on` veto and s2idle with the domain on; deep still refused | model `run_fallback()`, no-bound mutant caught |
| S6: the wakeup hold renewed by every failed retry | held only from a refusal to its retry; released in the fallback | model (found it); R3-hold mutant caught |
| S6: DMA-busy stuck domain (SysMMU refused every suspend) | SysMMU keeps translating across s2idle, untouched; deep still refused | model (DMA-stuck scenario, translation kept) |
| S6: no register access across s2idle | `sys_suspended`: retry parked, nothing armed, resume re-arms | code read; model resume path |
| S6: visibility | log on entry/end, rate-limited per sleep; `display_power_fallback`, `display_power`, sleep driver veto | W=1; sysfs code read |

### 12.4 R4 commits, tests, artifacts (packed at `7e66881ed`)

| Commit | What |
|---|---|
| `94a16993c` | iommu: keep translating across s2idle for a master with DMA not idle |
| `9bc383b06` | display + sleep driver: bounded refusal, `display-domain-on`, s2idle fallback, wakeup hold, sysfs, model |
| `7e66881ed` | section 12 (design, ledger) |

- **Build:** W=1 0 warnings on `drivers/video/fbdev/exynos/dpu_9810/`, `sec_ts_y771.o`,
  `exynos-iommu.o`, `exynos9810-sleep.o`, `pinctrl-exynos.o` and `exynos9810-max77705-muic.o`.
  Full Image EXIT 0 (vendor `bcmdhd_101_16` warnings only), and a re-make compiles nothing. DTBs
  byte-identical.
- **Host tests** (`/mnt/ssd/sleep3/tests-r4.sh`): every test rc 0. display-model 3569587/0,
  e9810-sleep 142/0, the rest as in 9.5.

| Artifact | sha256 |
|---|---|
| Image (`/mnt/ssd/sleep3/ko-r4`) | `42f8ad8e57b39200f7ce8270d423b1b87391c5f61b7406c41640ba8178b54a67` |
| config (`crownlte-int13.config`, unchanged) | `00f766de91941537471f1a693fab9605bfa29d127ab31663c3aa9d89b1cfed87` |
| DTB trial `exynos9810-crownlte-romram-v23a-sleep3` (unchanged) | `fc2943be00405614a79830cef849eb9ebc95a8a2d8242db49321efc86f665b16` |
| gekko `rom-ram/pack-romram-sleep3-r4/recovery.img` (68149248 bytes) | `2661e69faf5909df4bb57c6d6778ee1a0c76f01ef7e0d0ae078d2d5917c22b6e` |
| `manifest.json` | `52e28367427f3effff3ed584d7cd1aa5e9914fc3911a6e9465e14564d2d04ec5` |

The pack uses shim `bbea959`, ramdisk build-37, loader `9164fb06`, parent `a8198be0` and restore
RECOVERY `8763860c`. Against sleep3-r3, only the Image, loader, recovery, source, purpose and build
dir differ. Packer: `/mnt/ssd/sleep3/pack-sleep3-r4.sh`; this was the first pack of r4, and the
shim prune dry-run is empty. Copy with `SHA256SUMS` (verified) and `PROVENANCE.txt`:
`C:\Users\Patrick\tools\trial-romram-20261104\sleep3-r4\`. It contains device data, so do not
publish it.

## 13. R5 (Sol R5 = CHANGES on `3a1a5c611`): the count survives the retry's screen on

**Hardware.** The sleep3-r3 pack passed on the phone: 2 PASS 0 FAIL, clean to the 600 s deadline.

**Sol R5-S6.** With `want_on` true at the suspend, a persistent domain-off failure still blocked
sleep:
1. The first refusal counted and cleared `suspended_on`.
2. The retry then ran `dp_off()` (failed) and `dp_on()`.
3. That screen on succeeded on the retained domain, and the R4 clear in `dp_on()` reset the count.
4. Every later suspend was refusal #1 again, so the fallback was never reached.

The R4 model covered only `want_on` false.

### 13.1 Fix (`dpu_power.c`)

- **`dp_on()` no longer clears** (`:1511`). The retry's automatic screen on keeps the count.
- **The count clears only on:**
  - a successful screen off with the domain actually off (`:1253`; a successful domain-level off
    implies it, now checked);
  - a fresh explicit screen on that succeeds: `dpu_power_set(on)` when the screen was not on
    (`:1704`, `:1713`). A repeated unblank of a lit screen does not count;
  - the screen on at the resume of a suspend that went ahead (`:1823`). An abort clears
    `suspended_on`, so a refused suspend never gets there.
- **Effect with `want_on` true and the domain stuck:** refusal, retry (screen on again, count kept),
  refusal #2, fallback, s2idle sleep, resume (explicit screen on, count cleared), then the cycle
  repeats. That is a sleep at least every 3 attempts, and at most 2 refusals in a row.

### 13.2 Model

`stuck_scenario()` (`display-model-test.c:447`) runs every want_on pattern for both persistent
faults (domain off failing, DMA never idle):
- **0:** screen wanted off (blanked first);
- **1:** wanted on throughout (the retry's screen ons in between, Sol's case);
- **2:** random explicit screen on/off requests between attempts.

Checked:
- never more than `E9810_DP_STUCK_REFUSALS` refused attempts in a row since the last sleep or
  explicit fresh screen on;
- the first sleep within 3 attempts (patterns 0 and 1);
- four sleeps reached;
- the fallback ends at the next good screen off.

The model's screen ons are split like the kernel's: `dp_on_req()` (`:255`) for userspace,
`dp_on_resume()` (`:269`), and the retry's plain `dp_on()`.

**Mutants caught:** the R4 clear in every screen on (pattern 1 never sleeps; `:544`), no bound, and
the R3 hold. Result: `display-model-test: 5978144 checks, 0 failures`.

### 13.3 Ledger

| Item | Fix | Verified by |
|---|---|---|
| **S6** (R5) the retry's screen on reset the refusal count (`want_on` true) | the count clears only on a screen off with the domain off, a fresh explicit screen on, or the resume of a suspend that went ahead | model, all want_on patterns × both faults; R4-reset mutant caught |
| S6: a repeated unblank of a lit screen | not a fresh request: no clear | code read (`fresh_on`) |
| S6: screen-off clear with the domain still on | not cleared (domain must read off) | model (clear requires the domain off) |

### 13.4 R5 commits, tests, artifacts (packed at `41dc1290f`)

| Commit | What |
|---|---|
| `c0d0834bf` | `dpu_power.c`: the refusal count survives the retry's screen on |
| `b29d3af9f` | model: every want_on pattern, R4-reset mutant |
| `41dc1290f` | section 13 (ledger) |

- **Build:** W=1 0 warnings on `dpu_power.o`, the only changed kernel file. Full Image EXIT 0
  (vendor `bcmdhd_101_16` warnings only), and a re-make compiles nothing. DTBs byte-identical.
- **Host tests** (`/mnt/ssd/sleep3/tests-r5.sh`): every test rc 0. display-model 5978144/0, the
  rest as in 12.4.

| Artifact | sha256 |
|---|---|
| Image (`/mnt/ssd/sleep3/ko-r5`) | `1b72522e8ae04442966c602864dfaba1fcc979ac85052e03f3e0ea8fa3f868f0` |
| config (`crownlte-int13.config`, unchanged) | `00f766de91941537471f1a693fab9605bfa29d127ab31663c3aa9d89b1cfed87` |
| DTB trial `exynos9810-crownlte-romram-v23a-sleep3` (unchanged) | `fc2943be00405614a79830cef849eb9ebc95a8a2d8242db49321efc86f665b16` |
| gekko `rom-ram/pack-romram-sleep3-r5/recovery.img` (68149248 bytes) | `c0b15e83724636358f03883e9c4096f35e49ea19da4d734a3a8cd941919921c7` |
| `manifest.json` | `dde9d36d4fdc9366bbda62c4e07048ace72f90ea5b6d2a26ee025fc6a202d2dd` |

The pack uses shim `bbea959`, ramdisk build-37, loader `2d02c156`, parent `a8198be0` and restore
RECOVERY `8763860c`. Against sleep3-r4, only the Image, loader, recovery, source, purpose and build
dir differ. Packer: `/mnt/ssd/sleep3/pack-sleep3-r5.sh`; this was the first pack of r5, and the
shim prune dry-run is empty. Copy with `SHA256SUMS` (verified) and `PROVENANCE.txt`:
`C:\Users\Patrick\tools\trial-romram-20261104\sleep3-r5\`. It contains device data, so do not
publish it.

## 14. R6 (Sol R6 = CHANGES on `f8a5b5300`): no screen on resets the bound

**Sol R6-S6 [blocker].** The R5 "fresh" request (`dpu_power_set(on)` with the screen not on) also
matched every duplicate unblank:
1. A suspend is refused (state FAILED, `want_on` still true, count 1).
2. After the thaw, another unblank cancels the pending retry.
3. The screen is not on, so the request counts as fresh. Its screen on succeeds on the retained
   domain and clears the count.
4. Every suspend is refusal #1 again, and the fallback never comes.

`fb_blank()` and `dpu_fb_blank()` forward duplicate unblanks unfiltered. The R5 model ran due
retries before requests and accepted a request from FAILED as a reset.

### 14.1 Fix: the simplest rule to prove

The refusal count and the fallback end **only** when a screen off leaves the domain off
(`dpu_power.c:1259`), which is the proof that the stuck condition is over. Nothing else clears them:
no screen on of any kind (`:1517`), no unblank request, duplicate or not (`:1716`), no resume
(`:1827`), and no blank.

Under a persistent fault the count therefore only grows: at most `E9810_DP_STUCK_REFUSALS` (2)
refusals, then every suspend goes ahead as s2idle. That holds whatever the requests, their
duplicates or their order relative to the retries.

Staying in the fallback while the domain stays stuck costs nothing: deep is impossible with the
domain on anyway. The first screen off that leaves the domain off ends it, and deep is allowed again
from the next request.

### 14.2 Model

`stuck_scenario()` (`display-model-test.c:463`), for both persistent faults:
- **Patterns:**
  - 0: screen wanted off;
  - 1: wanted on throughout;
  - 2: random unblanks (duplicates included) and blanks, each placed before or after a due retry
    at random;
  - 3: a duplicate unblank after every refused suspend, before its retry (Sol's case).
- **Required for every pattern:** the first sleep within 3 attempts, never more than 2 refusals in
  a row, four sleeps, and the fallback ended by the next good screen off.

The random scheduler of `run_display()` also runs each due retry before or after the step's event
(`:602`). That exposed two timing gaps in the model itself, now fixed to match the kernel:
- the hold is relative to now (`pm_wakeup_ws_event()`), so an overdue retry still gets the slack
  (`:303`);
- an attempt that beats an overdue retry is the kernel's cancel-and-do-it-in-`dp_suspend()` case
  (`:393`), one bounded extra refusal.

**Mutants caught:** the R5 rule (fresh request and resume clear) under duplicate unblanks (`:575`),
the R4 reset, no bound, and the R3 hold. Result: `display-model-test: 8375575 checks, 0 failures`.

### 14.3 Ledger

| Item | Fix | Verified by |
|---|---|---|
| **S6** [blocker] duplicate unblanks restarted the refusal count | the count and the fallback end only when a screen off leaves the domain off; no screen on, request or resume clears them | model pattern 3 (duplicate unblank after each refusal, before the retry) for both faults; R5-rule mutant caught |
| S6: requests before / after due retries | random order in the scenario and in `run_display()` | model, all patterns |
| Model fidelity: hold timing, overdue retry | relative hold, overdue-retry allowance as in the kernel | model |

### 14.4 R6 commits, tests, artifacts (packed at `390923e08`)

| Commit | What |
|---|---|
| `2d5f201e2` | `dpu_power.c`: only a domain that went off ends the fallback |
| `0f63e2ae3` | model: duplicate unblanks, request/retry order, R5-rule mutant |
| `390923e08` | section 14 (ledger) |

- **Build:** W=1 0 warnings on `drivers/video/fbdev/exynos/dpu_9810/` and `sec_ts_y771.o`. Full
  Image EXIT 0 (vendor `bcmdhd_101_16` warnings only), and a re-make compiles nothing. The R5 clear
  string is gone from vmlinux. DTBs byte-identical.
- **Host tests** (`/mnt/ssd/sleep3/tests-r6.sh`): every test rc 0. display-model 8375575/0, the
  rest as in 12.4.

| Artifact | sha256 |
|---|---|
| Image (`/mnt/ssd/sleep3/ko-r6`) | `7555fbf7f1cff6110dfec748b2145355efed81d6dfa2c36da29444936fd454fd` |
| config (`crownlte-int13.config`, unchanged) | `00f766de91941537471f1a693fab9605bfa29d127ab31663c3aa9d89b1cfed87` |
| DTB trial `exynos9810-crownlte-romram-v23a-sleep3` (unchanged) | `fc2943be00405614a79830cef849eb9ebc95a8a2d8242db49321efc86f665b16` |
| gekko `rom-ram/pack-romram-sleep3-r6/recovery.img` (68149248 bytes) | `63c29046eeb2c6398830badfd381aaff0191e3356612327d58cc344c4dd0152a` |
| `manifest.json` | `440ba6c8b298e6daa62b79803624f8ab48e524c293737dcc3b8b744b069ac44e` |

The pack uses shim `bbea959`, ramdisk build-37, loader `7168f337`, parent `a8198be0` and restore
RECOVERY `8763860c`. Against sleep3-r5, only the Image, loader, recovery, source, purpose and build
dir differ. Packer: `/mnt/ssd/sleep3/pack-sleep3-r6.sh`; this was the first pack of r6, and the
shim prune dry-run is empty. Copy with `SHA256SUMS` (verified) and `PROVENANCE.txt`:
`C:\Users\Patrick\tools\trial-romram-20261104\sleep3-r6\`. It contains device data, so do not
publish it.
