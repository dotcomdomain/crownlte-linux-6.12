# crownlte 6.12: sleep-2, the 4.9 screen off/on, touch at screen off, brightness control

Branch `crownlte-sleep-2` from `c62845115` (sleep-1, approved in Sol R3). Build-only stage: nothing
here has run on the phone. K49 = the 4.9 tree on gekko `/root/crownlte-hid-kernel`.

What sleep-2 adds, each behind a DT opt-in (`exynos9810-crownlte-sleep2.dtsi`):

1. **Screen off/on as 4.9 does it** for Android's blank (`FBIOBLANK`) and for system suspend
   (`dpu_power.c`, section 2). The DPU power domain is really switched off, so the sleep-1 deep-sleep
   display veto lifts while the hardware check stays.
2. **Touch at screen off**: sensing stops and restarts with the screen (section 4).
3. **Brightness control**: the 4.9 brightness sequence for every level, the owner's 4.9 floor, and
   brightness 0 at screen off (section 5). This was requested after hw-2's review found the
   backlight read-only.
4. **Trial**: one screen off/on cycle and one suspend/resume with the screen off, at 200 s, with
   PASS/FAIL lines (section 8).

**No PMIC write anywhere in sleep-2.** No new owner gate is opened (section 3).

## 1. 4.9 references

| What | K49 |
|---|---|
| Screen off | `dpu_9810/decon_core.c` `_decon_disable()`: `decon_reg_stop()`, panel suspend; `dsim_drv.c` `_dsim_disable()`: `dsim_reg_stop()`, `phy_power_off()`, panel power off; `pm_runtime_put` (genpd pd-dpu off) |
| Screen on | `_decon_enable()` / `_dsim_enable()`: pd-dpu on, `dpu_sysreg_set_dphy()`, `phy_power_on()`, `dsim_reg_init()` (`dsim_reg_set_clocks()`, lanes, `dsim_reg_set_config()`), panel reset, `dsim_reg_start()`, panel init, `decon_reg_init()`, DPP init, windows, `decon_reg_start()`, display on after the first frame |
| pd-dpu | 4.9 DT `pd-dpu@14064020`: `cal_id 0xB1380004`, `need_smc 0x16010204` (DTZPC save/restore SMC `0x82000410`) |
| MIPI PHY isolation | PMU `0x70C` bit 0 (`phy_power_on/off`) |
| Panel tables | `panel/s6e3ha8/s6e3ha8_crown_a3_s0_panel.h`: display off, exit (sleep in), init (incl. DSC/PPS, set-bl), COPR, display on |
| Touch | `input/touchscreen/sec_ts/sec_ts.c` `touch_fb_notifier_callback()` -> input close/open; `SEC_TS_CMD_SENSE_OFF 0x11` / `SENSE_ON 0x10` (`sec_ts.h:200`) |
| Brightness | `panel/panel_bl.c` (`panel_bl_set_brightness()`, PAC steps, AOR/IRC interpolation, fault floor 0f2943f3), `panel/s6e3ha8/s6e3ha8.c` (gamma/HBM/maptbls), `panel/dimming.c`, `s6e3ha8_crown_a3_s0_panel_dimming.h` |

## 2. Screen off/on (`drivers/video/fbdev/exynos/dpu_9810/dpu_power.c`)

Opt-in is `samsung,display-power-control` on `decon_f`. With `samsung,display-power-off-domain`
the domain is switched too ("domain level", which both sleep2 DTBs use); without it only the panel
sleeps and DECON stops ("panel level").

**Off** (`dp_off()`, under `panel_lock` + `hw_lock`, TE trigger masked, DSIM command window open):
1. Panel calibration (`pb_prepare()`, read only).
2. Brightness 0 through the 4.9 tables (section 5).
3. The first time only: record SBoot's DSIM/DPHY/DECON/DSC/DMA/SYSREG configuration ("golden").
4. Record the frame on screen.
5. DECON stop: per-frame, then instant off on a timeout (4.9 `decon_reg_stop()`).
6. Panel display off + exit (sleep in) tables; report 0 to the backlight.
7. Domain level only:
   - `dsim_reg_stop()` (HS clock off, OSC, lanes off, escape/word clocks off, PLL off, SW reset);
   - PHY isolation (PMU `0x70C` bit 0 = 0);
   - TE IRQ disabled;
   - the SysMMUs disabled synchronously by their driver
     (`exynos_iommu_master_pd_off_prepare()`), DECON keeping its runtime-PM reference (section 12,
     S1);
   - lockless register readers gated (section 7) and the CMU_DPU clocks fenced (S10);
   - `cal_pd_control(0xB1380004, 0)`.
8. Then `DP_OFF`, or `DP_FAILED` on any error. `EXYNOS9810_DISPLAY_OFF` is notified.

**On** (`dp_on()`), in the 4.9 order:
1. Domain on, verified on PMU `DPU_STATUS` 0x4024; clock fence and register gate lifted; then the
   SysMMUs programmed again (`exynos_iommu_master_pd_on_restore()`); TE IRQ on.
2. SYSREG_DPU `MIPI_PHY_CON`/`TE_QACTIVE`; PHY isolation released.
3. `_dsim_enable()` replay with the recorded values: OSC, DPHY reset, SW reset, escape prescaler,
   DPHY timing/BIAS/DTB/ACTRL/PLL PMS, PLLTMR, PLL lock, lanes, 400 µs, DPHY reset release, word
   clock, lane escape clocks, `dsim_reg_set_config()` with the CONFIG shadow. Then wait for LP-11.
4. `decon_reg_init()` (recorded global/DSC/data path values, DMA common).
5. DPP init, then the windows of the commit still held (`d->active`, through the driver's own
   `dpu_hw_dpp_config()`/`dpu_hw_win_config()`), else the recorded frame.
6. Panel reset pulse; `dsim_reg_start()` (HS clock).
7. Panel init table (incl. DSC/PPS and set-bl at the current level) + COPR.
8. `decon_reg_start()`; first frame (≤500 ms).
9. Display on; RDDPM must read normal display (`(pm & 0x7c) == 0x1c`).
10. Trigger restored, brightness published, `EXYNOS9810_DISPLAY_ON` notified.

**Failure** never hangs: every wait is bounded (4.9 limits). A failed screen on is unwound at once
to stopped / panel asleep / PHY isolated / domain off (S6). It logs
`display power: screen on (...) FAILED at <step>: <err>` and enters `DP_FAILED`. A retry worker
then repeats the whole off/on cycle at 1, 4, 16 and 64 s, then every 5 min, while the screen should
be on. A failed or refused screen off is retried the same way while it should be off.

**Entry points:**
- `dpu_fb_blank()`: UNBLANK = on; POWERDOWN or NORMAL = off. It always returns 0 (display-only
  failure).
- `dpu_pm_suspend/resume`: the screen is always off across a system sleep, and is on again after
  resume only if it was on before.
- `dpu_apply` and the command window refuse while the screen is off.

**Lifetime:** unbind or shutdown with the screen off leaves it off and does not drop the runtime-PM
reference twice. The trial never cancels itself. No transition runs after stop.

## 3. Every hardware write and its gate

| Where | Write | Value | Gate |
|---|---|---|---|
| screen off/on (domain level) | PMU `0x70C` bit 0 (MIPI PHY isolation) | 0 at off, 1 at on (4.9 `phy_power_off/on`) | DT `samsung,display-power-off-domain` + `samsung,dsim-phy-isolation = <0x70c>` (exact value required) |
| same | pd-dpu through `cal_pd_control()` (CMU_DPU save/restore by CAL, DTZPC SMC `0x82000410` with `need_smc 0x16010204`) | off / on | DT `samsung,dpu-pd-cal-id = <0xb1380004>` + `samsung,dpu-pd-need-smc = <0x16010204>` (exact values required, as 4.9) |
| same | DSIM link (`0x16080000`): INTSRC/INTMSK, CLK_CTRL, CONFIG, SWRST, PLLCTRL, PLLTMR, SFR_CTRL, config words (4.9 `dsim_reg_set_config()` list) | SBoot's own, recorded at the first screen off | as above |
| same | DSIM DPHY (`0x16160000`, new DT window): DCTRL MC/MD0..3, BIAS, DTB, ACTRL, PLL_CTRL | recorded | as above |
| same | SYSREG_DPU (`0x16010000`, new DT window): `DISP_DPU_MIPI_PHY_CON`, `DISP_DPU_TE_QACTIVE_PLL_EN` | recorded | as above |
| screen off/on (both levels) | DECON-F `GLOBAL_CONTROL`, `HW_SW_TRIG_CONTROL`, `SHADOW_REG_UPDATE_REQ`; at on also the `decon_reg_init()` list + DSC0/DSC1 (32 words each) | 4.9 stop/start; recorded values | DT `samsung,display-power-control` |
| same | DPU DMA common (6 words), IDMA/DPP per channel, windows | recorded / the held commit | same |
| same | Panel DCS: display off, exit (sleep in), init (incl. DSC/PPS), COPR, display on | the 4.9 crown_a3_s0 tables, per-packet allowlist (`pr_active` only inside each call) | same |
| same | Panel reset GPIO gpa3-4: low 10 ms, high 5 ms (4.9 `__set_panel_power()` reset part) | as the level-2 recovery, pin state verified before and after | same |
| brightness (section 5) | Panel DCS: the 4.9 `PANEL_SET_BL_SEQ` packets only (F0 key, CA gamma, B1 AOR, B5 TSET/MPS/ELVSS, B5[22] ELVSS temp, F4 VGH/VINT, B4 ACL, 55 ACL on/off, B8[18] IRC, B8 IRC on, B1[6]/B8[0x53] POC comp, F7, F0 key off) | the 4.9 table-mode values for the level | DT `samsung,brightness-control` on the panel node; the existing `pb_write()` shape allowlist (unchanged); MTP cross-check |
| touch | I2C `SENSE_OFF` (0x11) / `SENSE_ON` (0x10), length 0 | 4.9 opcodes | DT `samsung,touch-follow-display`; the driver's write allowlist (SENSE_OFF added) |

Reads only: PMU `DPU_STATUS`, DSIM/DPHY/DECON/DMA/DPP/SYSREG (recording, waits), panel RDDPM/ID/
status, and the panel's B3 (HBM gamma), B5[22]/B5[23] (ELVSS temp), C8 (MTP) and the set-bl
registers for the read-back.

**PMIC:**
- No PMIC register is written and no regulator is touched, so the panel's S2DOS05 rails stay on.
  At screen off the panel only sleeps; it draws more than with 4.9's rail cut. 4.9's rail-off
  variant would need PMIC writes under a named, closed owner gate (`OWNER GATE S2-PANEL-RAIL`: not
  implemented, closed).
- The touch rails are not touched either; the variant that cuts them is `OWNER GATE S2-TOUCH-RAIL`:
  not implemented, closed.

## 4. Touch (`drivers/input/touchscreen/sec_ts_y771.c`)

At screen off, 4.9 closes the input device and powers the IC off. This 6.12 driver may power the
rails on only twice per boot (ACPM touch policy, `ACPM_MFD_TOUCH_MAX_ON`, enforced in the driver
and in the ACPM transport). So a rail cycle per screen off is impossible without changing that
policy, which needs a PMIC gate.

Instead, as the minimal change requested for hw-2 compatibility:
- **Off**: IRQ off, `SENSE_OFF` (the 4.9 opcode), every finger released.
- **On**: `SENSE_ON`, stale events drained, IRQ on.

Both run from a display notifier (`EXYNOS9810_DISPLAY_OFF/ON`) and from the touch driver's own
system PM callbacks. Resume restarts sensing only if the screen is on. Lowpower/double-tap/AOD are
not supported, as before. Counters appear in the driver's log lines.

## 5. Brightness control

hw-2's review found that `panel_ro_update_status()` refused every change (int6 design), and the
boot sent a fixed 44700. So the slider did nothing, and "brightness 0 through the existing path"
was impossible. sleep-2 now sends real brightness as 4.9 does.

**What is sent.** The 4.9 crown_a3_s0 `PANEL_SET_BL_SEQ` for the requested level, in table mode
(4.9 `dim:table`):

| Item | Source |
|---|---|
| Gamma, rows 0..73 | 4.9's `dimming.c` from the panel's MTP (C8) |
| Gamma, HBM rows | interpolated between row 73 and the panel's HBM gamma (B3), per brightness step, as `generate_hbm_gamma()` |
| AOR | `aor_interpolation()` over `crown_a3_s0_dimming_aor_table`, at the PAC step's brightness |
| ELVSS, VINT | the table-mode `crown_a3_s0_dimming_*` tables, 25 °C plane |
| ELVSS temp | B5[22] below row 74, B5[23] from row 74 |
| MPS | per `getidx_mps_table()` |
| ACL | power save on; OPR 15 %, or 8 % in HBM; start point by HBM |
| IRC | `irc_interpolation()` of row 73, mode byte 0x69 |
| POC comp 2 | per row |

Everything else is the fixed 4.9 bytes.

**Code:**
- `panel49/dimming.c`, `dimming.h`, `dimming_gamma.h` are the 4.9 files, with mechanical edits only
  (`tools/testing/crownlte/fix_dimming.py`): helpers static, exported names prefixed `panel49_`,
  `in_range` renamed `dim_in_range`.
- `panel49/s6e3ha8_crown_tables.h` is generated by `extract49.py` from the 4.9 headers
  (initialisers copied, made const).
- `panel49/panel_brt49.c` ports the 4.9 `panel_bl.c`/`s6e3ha8.c` functions, keeping their names.

4.9 later loads the panel's dim flash (POC reads) and switches to flash mode. This port does not
read the flash, so it stays in table mode, which is what 4.9 sends at probe or whenever the flash
is not loaded.

**Verification (host, `tools/testing/crownlte/panel-brt-test.sh`):** 198 checks, 0 failures.
- **Oracle.** The 4.9 kernel printed, for this phone, the MTP offsets (`init_dimming_mtp`) and all
  87 rows of its table-mode gamma (`print_gamma_table`). These were recovered from 11 last_kmsg
  captures by majority vote (`vote49.py`; every line agreed in ≥5 captures, no ties) into
  `panel-brt-oracle.h` (`oracle49.py`).
- **Gamma.** The port, given that MTP, reproduces all 87 rows bit for bit.
- **4.9 log line.** For brightness 20000 the 4.9 log says
  `plat_br:20000 br[1736]:20014 nit:301(299.39) acl:on(5)`; the port computes the same step,
  brightness of step, luminance, interpolated luminance and ACL.
- **44700.** The port's sequence equals the 44700 sequence verified byte by byte against the 4.9
  object (`panel-brightness.md`).
- **Coverage.** Every level 0..44700 builds 15 packets, with a non-decreasing luminance and an AOR
  within vtotal.
- **Table dimensions.** Compile-time asserts confirm that the table-mode tables have the maptbl
  dimensions, so 4.9's `maptbl_memcpy()` really replaces them.
- **DT.** The DT `samsung,mtp-expect` equals the oracle MTP.

**Runtime.**

*Calibration.*
- The MTP (C8, 34 bytes) and ELVSS temp 0 are read once with the existing calibration reads, under
  the level 2 key, read only.
- The MTP is cross-checked against DT `samsung,mtp-expect`: bytes 1..33 and the one bit of byte 0
  that 4.9 uses. A mismatch disables brightness control and keeps the 44700 fault-display level.
- Then the 4.9 gamma table is computed once. 4.9's own `[GAMMA_CENTER]` dump goes to the log, so
  it can be compared with the 4.9 logs.

*Requests.*
- The `panel` backlight's `update_status` hands the request to the DECON driver, which reports the
  level the panel will show. That level is max(request, `samsung,brightness-floor` = 20000, the
  owner's 4.9 floor from commit 0f2943f3), capped at 44700.
- A work item sends the sequence. Requests coalesce, at most one sequence goes out per 20 ms, and
  the latest request wins. Each send runs under `panel_lock`, inside the DECON command window
  (`dpu_cmd_window_begin()`: hw_lock, TE trigger masked).

*Keys.* Level 2 key on `F0 5A 5A`, off `F0 A5 A5` (the 4.9 bytes). The key off goes out after any
failed packet. No other key is used by the brightness sequence. The screen off/on tables use the
4.9 KEY1 `9F A5 A5` (on) / `9F 5A 5A` (off) and KEY3 `FC 5A 5A` / `FC A5 A5`, checked against K49
`CROWN_A3_S0_KEY*_ENABLE/DISABLE`.

*Volatile registers only.* Only the set-bl packet shapes the existing `pb_write()` allowlist
already permits (unchanged), and no MTP/OTP/NVM write, POC/flash command or F1/FC-keyed write.

*Screen off and on.*
- Screen off sends brightness 0 (row 0, 2 nit) before the display off.
- Screen on (init table) and the panel recovery send the current level.
- Requests while the screen is off are kept and sent at the screen on.
- Before the boot sequence (`fault-display-brightness-at-ms`), a request only updates the level
  that the boot sequence then sends.

*Read-back.* It compares CA/B1/B5/F4/B8 with the sequence actually sent.

*Counters* in `/sys/devices/platform/16030000.decon_f/display_power`: `brightness request floor
sent failed deferred same`.

*hw-2 compatibility (int12 merge).*
- `dpu_cmd_window_begin()` is unchanged.
- Every brightness sequence opens and closes its own level 2 key in one window, so hw-2's shared
  outstanding-keys state (`panel_keys_left`) never sees a key left on by sleep-2.
- hw-2's `dpu_panel_reapply_state()` should restore brightness with `pb_send_level(d,
  d->pb_target, true)` (or `pb_send_bl()`), the same call the recovery here uses.

## 6. The deep-sleep display gate

`e9810_display_arbiter_ok(domain_on, scanning, drv_capable, trial)` allows deep when:
- the DPU domain is off;
- or the driver reports `drv_capable == 2`, meaning sleep-2 at the domain level will power it off
  in its suspend callback;
- or, only in the retention trial, as in sleep-1.

The late (noirq/syscore) check is unchanged: on the daily DT it still requires the hardware
(PMU `DPU_STATUS`) to show the domain off. `exynos9810_dpu_deep_state()` reports "stopped" only
when the screen is off and the domain is off.

Host test `e9810-sleep-test`: 125 checks, 0 failures.

## 7. Register gate and lifetime fixes

Readers outside `hw_lock` must not touch a powered-off domain, or they cause a bus error. These are
the diagnostics, the idle/fb0 snapshot works, `EXYNOS_DPU_DUMP`, the self-test, the rate/selftest
works and the sleep driver's DECON read. All of them now go through `regs_lock`/`regs_off`:
- `regs_off` is set before `cal_pd_control(off)` and cleared after the domain is back.
- The sleep driver reads GLOBAL_CONTROL through `exynos9810_dpu_decon_gc()`.
- A failed SysMMU restore turns the domain off again and retries, rather than scanning out
  untranslated (section 12, S1).

## 8. Trial and test plan

**Prerequisite for any real system sleep (T-S below):** the GPU system-sleep fix
`crownlte-gpu-pm-1` (sleep-1 R2-S8). Without it, bound Mali vetoes every suspend. The 200 s trial
does not need it: it calls the DPU's own PM callbacks, not a system suspend.

Vehicle: ROM-RAM RECOVERY as int10 (`pack-romram-sleep2`, shim bbea959, ramdisk build-37), trial
DTB `exynos9810-crownlte-romram-v23a-sleep2`.

**T0, boot (expect in the log):**
- `display power: domain level: blank and system suspend turn the screen off as 4.9 (...); no PMIC write, trial scheduled`
- `panel-bright: brightness control: 4.9 table-mode sequence, floor 20000 ...`
- touch `running, sensing follows the screen (sleep-2)`
- sleep `display: deep only with the DPU domain off ...`
- at the boot brightness: `panel-bright: 4.9 table-mode brightness ready (0): MTP 00 49 12 70 ... (DT check match)`,
  4.9's `[GAMMA_CENTER_START]` table, then `panel-bright: RESULT PASS ... read-back MATCH`.

**What the owner sees:**
1. Boot as usual.
2. Once Lineage is up, moving the brightness slider changes the brightness. Anything below the
   floor shows as the floor (about 300 nit).
3. At 200 s uptime:
   - the screen dims to minimum for an instant and goes black for 5 s;
   - it comes back at the same brightness with the same picture;
   - 5 s later it goes black again for about 10 s. Touch does nothing while it is black;
   - it comes back.

**Log for the trial:**
- `display power: trial start ...`
- `screen off (trial): domain level, N us, domain off`
- `screen on (trial): domain level, N us, RDDPM 0x9c`
- `trial 1 screen off/on: PASS`
- the second `screen off (trial)`; the suspend callback finds the screen already off and the
  resume callback leaves it off; then `screen on (trial)` and
  `trial 2 suspend/resume with the screen off: PASS`
- `trial done: 2 PASS 0 FAIL`

Touch: `sensing off (screen off): SENSE_OFF 0` / `sensing on (screen on): SENSE_ON 0`.

`cat /sys/devices/platform/16030000.decon_f/display_power` shows the state and all counters.

**T1, Android blank (no gate):** press power to blank, wait 10 s, press power.
- Expect `screen off (blank)` / `screen on (unblank)` and touch off/on lines.
- The picture comes back at the slider's brightness.
- Repeat 20 times; the `display_power` counters show `failed 0`.

**T2, brightness:** slider from minimum to maximum and back.
- Expect counters `sent` rising, `failed 0`, and visible steps.
- Values below 20000 stay at 20000.
- Auto-brightness ramps coalesce (`same` / at most 50 sequences per second).

**T-S, system sleep with the screen off** (needs `crownlte-gpu-pm-1`):
- s2idle as sleep-1 T1.
- Deep as sleep-1 T2, which is no longer vetoed by the display: `deep request: deep allowed`,
  sleep driver `display domain_on 0`.
- After the wake, the screen comes back on with power.

**Failure signatures:**

| Seen | Meaning |
|---|---|
| `screen off (...) FAILED at <step>` | that step failed; the screen is dark (`FAILED`); the retry worker runs a full cycle |
| `screen on (...) FAILED at DPHY PLL lock / DSIM HS clock / DPHY clock lane not in stop state` | the DSIM replay did not bring the link up: report the `SBoot configuration recorded:` line |
| `... FAILED at no frame after the DECON start` / `panel RDDPM not normal display` | DECON or panel did not start; retries follow; a reboot restores the display |
| `... FAILED at DPU domain on (cal_pd_control)` / `SysMMU resume` | domain or SysMMU did not come back; the screen stays dark and retries; reboot |
| `panel-bright: MTP (C8) ... differs from DT samsung,mtp-expect` | different panel MTP: brightness stays at 44700, as before sleep-2 |
| `panel-bright: brightness N: <err>` | a set-bl packet failed; the level is retried on the next request |
| `brightness 0 before the screen off: <err>` | not fatal; the screen off went on |

**Recovery:** as sleep-1 section 11.5. A dark screen with the system running is recovered by
power + volume down, or by a reboot from adb.

## 9. Risks

1. **The DSIM/DPHY replay has never run.** The recorded SBoot values are the same registers 4.9
   computes, but the order and wait points are checked only against the 4.9 source. Signatures are
   in section 8.
2. **Clock framework reads while the domain is off.** The CMU_DPU clocks are fenced (S10), and
   only the 8 BLK_DPU CAL vclks are covered. Another clock provider reading CMU_DPU directly would
   not be.
3. **Panel rails stay on**, so the screen-off current is above 4.9's. That costs battery, not
   correctness.
4. **Brightness is table mode, not flash mode.** The owner's running 4.9 uses the panel's dim flash
   after ~0.5 s. The two differ slightly in gamma/AOR per level; the floor (20000) and 44700 rows
   are the same 4.9 algorithm, verified on this panel's data.
5. **Fixed temperature and ACL.** Temperature is fixed at 25 °C (4.9 changes the ELVSS/VINT plane
   only when userspace writes the panel temperature node), and ACL power save is fixed on
   (4.9 `adaptive_control` default).
6. **Brightness 0 at screen off** is a 2-nit frame for a few milliseconds before display off. 4.9
   does the same when Android sets 0 first.
7. **Doze.** HWC's `S3CFB_POWER_MODE` (doze) is still ignored; only `FBIOBLANK` blanks.
8. **Calibration needs a normal display state.** `pb_prepare()` needs normal display at the screen
   off. If the panel is in a bad state then, the next screen on is refused (`FAILED`, retries) until
   a calibration succeeds.
9. **No real suspend before `crownlte-gpu-pm-1`.** Only the trial and blank paths can be exercised
   before it.

## 10. Commits, build results, artifacts

See section 11 (filled in by the artifacts commit).

## 11. Commits, build results, artifacts (build-only, not run, not reviewed)

Commits on `c62845115`:

| Commit | What |
|---|---|
| `f56e3a2d3` | sleep gate model (`drv_capable == 2`), display off/on notifier API, host test |
| `3f80cfba7` | `dpu_power.c`: the 4.9 screen off/on, panel wrappers, blank/PM/apply guards |
| `bc1f849fd` | touch sensing follows the screen |
| `2a937aac8` | `exynos9810-crownlte-sleep2.dtsi`, trial + daily DTS, `crownlte-sleep2.config` |
| `8ec82885c` | register gate, trial self-cancel, runtime-PM tracking, stop |
| `09b4f5c7b` | `panel49/` (4.9 dimming, generated tables, brightness engine), host test + oracle |
| `23d5cb13f` | brightness control |
| `79c6f16b1` | DT brightness opt-in (floor 20000, MTP check) |
| `a1c8d0fd2` | this document (packed at this commit) |

Build:
- Full `Image` builds with 0 warnings outside the pre-existing vendor `bcmdhd_101_16` (73, as in
  the sleep-1 baseline). A re-make at `a1c8d0fd2` compiles nothing.
- W=1 (forced): 0 warnings on `dpu_9810/` (including `panel49/`), `sec_ts_y771.o` and
  `exynos9810-sleep.o`.
- Host tests: `e9810-sleep-test.sh` 125/0, `panel-brt-test.sh` 198/0.

| Artifact | sha256 |
|---|---|
| Image (`/mnt/ssd/sleep2/ko`) | `a3f7ea7deb6c3bb96e0e3a5e480550d0bf8c4a9acdf5f8502c1a3a789f3b2e0b` |
| config (`crownlte-sleep2.config` = sleep-1) | `dcceff371fcbcab94c478f1427a654a1e662c92d5c13541235bde0b13cf2c708` |
| DTB trial `exynos9810-crownlte-romram-v23a-sleep2` | `c51b0466be8f97ad682e2cad1338c1514bc39b327df55c4768a68275f9ce717d` |
| DTB daily `exynos9810-crownlte-sleep2` (built, not packed) | `e37225cbe538840d202319df0b6b24c592ad955b9bca06943d81cb3134599fdb` |
| gekko `rom-ram/pack-romram-sleep2/recovery.img` (68149248 bytes) | `342b395ae79202bcd1c89c362ce413e615797e342ec55cff844654c9203ca9fc` |
| `manifest.json` | `634f13b9991904bb9333825c5cbf7a0117bb7e5dd560b1f9916a4b952aedf899` |

The pack used ramdisk build-37 `8c6bdaee...`, shim `bbea959`, loader `51c4c9af`, parent `a8198be0`
and restore RECOVERY `8763860c`. Packer: `/mnt/ssd/sleep2/pack-sleep2.sh`. Copy with
`SHA256SUMS` and `PROVENANCE.txt`: `C:\Users\Patrick\tools\trial-romram-20261104\sleep2\`. The
image contains device data, so do not publish it.

DTB differences against the bases (decompiled):
- trial against the sleep-1 trial: `decon_f` (7 register windows, the power-control properties,
  trial 200000 ms, no `stop-on-deep-suspend`), the touchscreen `follow-display`, the panel
  brightness properties, and the sleep node without `deep-display-retention-trial`;
- daily against int10 daily: the sleep-1 opt-ins plus the same sleep-2 nodes, with no trial and no
  `no_console_suspend`.

## 12. Sol R1 (CHANGES on `9c087e990`) and r1

Eleven items, all fixed on top of `9c087e990`. Line numbers are at `aec16c54b`.

| # | Fix (file:line) |
|---|---|
| S1 blocker | DECON-F keeps its runtime-PM reference. A device-link put only queues the SysMMU suspend, and system suspend holds an extra reference. Before the domain off, `exynos_iommu_master_pd_off_prepare()` (`drivers/iommu/exynos-iommu.c:2161`) disables every DPU SysMMU synchronously under `rpm_lock`: the 4.9 `__sysmmu_disable()` writes, clocks off, IRQ masked, `mpd_off` set. While `mpd_off` is set, the runtime/system PM callbacks skip the registers (`:1279`, `:1304`), as do attach, and a detach just clears the flag. After the domain is on, `exynos_iommu_master_pd_on_restore()` (`:2201`) programs them with readback; a failed restore turns the domain off again. Order in `dp_domain()` (`dpu_power.c:613`): SysMMU prepare, register gate, clock fence, `cal_pd_control(off)`; then `cal_pd_control(on)`, fence/gate lifted, SysMMU restore. The SysMMU driver's own system resume, which runs before DECON's, no longer touches a powered-off SysMMU. |
| S2 blocker | `dpu_process()` (`decon_drv.c:1694`) takes `hw_lock` and drops the frame when the screen is off or the domain is down (`e9810_dp_commit_ok()`), before `dpu_pending_resolve()` or any register access. As in 4.9 `decon_set_win_config()`, user fences signal without an error; kernel commits get `-EAGAIN` (`:1751`). Counter `nr_off_drops`. |
| S3 | `commit_lock` (`dpu9810.h`) is held by `dpu_process()` (`decon_drv.c:1687`) from the off check and pending resolution to the publication of `d->active` and the release of the old commit. `dp_off()`/`dp_on()` take it first (`dpu_power.c:699`, `:903`), so `dp_windows()` restores exactly the commit last programmed and nothing frees it meanwhile. Lock order: `commit_lock`, `panel_lock`, `hw_lock`. |
| S4 | `dp_dsim_init()` restores `CLK_CTRL` bits 25/24 (`NONCONT_CLOCK_LANE`/`CLKLANE_ONOFF`) from the record before the configuration words, as 4.9 `dsim_reg_set_config()` → `dsim_reg_enable_noncont_clock()`, then verifies them (`dpu_power.c:453`). `dp_dsim_start()` therefore decides the HS-ready wait on what the hardware has. |
| S5 | The first screen off reads the calibration into a scratch copy. Without a known-good one (`e9810_dp_off_gate()`, `dpu_power.c:732`) the off is refused: trigger restored, the screen stays on, `-EAGAIN`, retried. A failed later read keeps the old calibration. System suspend with a refused off keeps the screen on (the deep gate sees the domain on: s2idle); resume reschedules the retry. |
| S6 | `dp_unwind()` (`dpu_power.c:818`) runs after any failed screen on. `dp_on()` records each step before attempting it; `e9810_dp_unwind()` turns that into the undo list: trigger mask, DECON stop, panel display off + sleep in, DSIM stop, PHY isolation, TE off, SysMMU off + domain off. The end state is verified. The original error is kept; cleanup failures are logged (`cleanup FAILED at ...`) and counted (`unwind`/`unwind_failed` in sysfs). Failed or refused offs are retried as well (`dp_schedule_retry()`, `:1011`). |
| S7 | Requests stay in `pb_req`. `pb_hw_level()` (`panel_bright.c:663`, `e9810_pb_hw_level()`) gives the boot level `pb_target` (44700) whenever the 4.9 table mode is unavailable or nothing was requested. `pb_send_bl()` (`:716`) sends that level (table or fixed sequence), so screen on and recovery never fail on a rejected level. `pb_level` records what was sent; the setter reports 44700 while the tables are refused. |
| S8 | The worker checks the 20 ms interval under `panel_lock` against the end of the last sequence and reschedules itself when early (`panel_bright.c:1165`, `e9810_pb_wait()`, wrap-safe; counter `rate`). |
| S9 | `sec_ts_screen_apply()` (`sec_ts_y771.c:1104`) keeps what is wanted (screen off / system suspend) apart from what the IC acknowledged (`e9810_ts_plan()`). A failed SENSE_ON leaves the IRQ off; a failed SENSE_OFF keeps it pending. Both are retried by `sec_ts_screen_work()` (`:1163`, freezable workqueue, 100 ms doubling to 5 s) while still wanted. Resume follows the notifier state. IRQ disable/enable are balanced by their own flag. |
| S10 | `exynos9810_clk_pd_fence()` (`drivers/clk/samsung/clk-exynos9810-composite.c:1400`, header `<soc/samsung/exynos9810-clk-pd.h>`). The BLK_DPU CAL vclks are tagged at registration. Fencing records enable state and rate under a lock that also covers every CMU access of those clocks. While fenced, `is_enabled`/`recalc_rate` return the record (`:1543`), enable/disable are recorded and applied at the release, and `set_rate` returns -EBUSY. The vendor file's missing prototypes and the misused kernel-doc comment are fixed, so the touched clock files build W=1-clean. |
| S11 | `exynos9810_display_register_notifier()` (`dpu_power.c:237`) serialises with notifications (`dp_nb_lock`) and calls the new subscriber with the current state before returning. The touch probe (`sec_ts_y771.c:1068`) therefore starts with sensing off if the screen is already off. |

**hw-2 / int12 merge:**
- The touch changes are confined to the sleep-2 functions: `sec_ts_screen_apply()`/`_work()`, the
  notifier callback, the PM callbacks and the probe lines.
- The display key bytes are unchanged and equal 4.9:
  - KEY1 `9F A5 A5` on, `9F 5A 5A` off;
  - KEY2 `F0 5A 5A` on, `F0 A5 A5` off;
  - KEY3 `FC 5A 5A` on, `FC A5 A5` off.
  They can move to hw-2's single key table.
- `dpu_cmd_window_begin()` is untouched.

**Host tests:**
- New `tools/testing/crownlte/display-model-test.sh`: the shared decisions in
  `<soc/samsung/exynos9810-display-model.h>` driven through random blank/unblank/system
  suspend/commit/retry/brightness/touch sequences. Failures are injected at every step:
  calibration, domain on/off, SysMMU restore, each screen-on step, I2C. Checked after every event:
  - ON means the hardware is up;
  - OFF and every clean unwind mean the hardware is stopped/isolated/off;
  - no commit touches DECON while off;
  - no SysMMU is on with the domain off;
  - the scanned frame is `d->active`;
  - sequences are at least 20 ms apart, and the level is 44700 without the tables;
  - the touch IRQ is on only with the screen on and the IC sensing.
  Liveness is checked once failures stop. Result: 2090539 checks, 0 failures; 40 runs per level
  with about 63000 screen on/off, 11856 unwinds and 108 refused first offs.
- `e9810-sleep-test.sh`: 125/0. `panel-brt-test.sh`: 198/0.

**r1 build and artifacts (packed at `32ca92ec5`):**
- Full Image builds with 0 warnings outside vendor `bcmdhd_101_16`.
- W=1 is clean on `dpu_9810/`, `sec_ts_y771.o`, `exynos9810-sleep.o`, `exynos-iommu.o` and the two
  touched clock files.

| Artifact | sha256 |
|---|---|
| Image (`/mnt/ssd/sleep2/ko-r1`) | `5b579114f7c2284728d01da3b6d487f97ad8afe079bd7e4e4d2749c716527947` |
| config | `dcceff37...` (unchanged) |
| DTBs | unchanged: trial `c51b0466...`, daily `e37225cb...` |
| gekko `rom-ram/pack-romram-sleep2-r1/recovery.img` | `1841faac746403315049b74f372bae32887eaaa4bfa9afd32b5618a82158f95f` |
| `manifest.json` | `83332c43b1b0e5e7598cfb34e916b7ef757fe64a98b00eda0c2c8e04cc3c0da5` |

Packer: `/mnt/ssd/sleep2/pack-sleep2-r1.sh`. Copy with `SHA256SUMS` and `PROVENANCE.txt`:
`C:\Users\Patrick\tools\trial-romram-20261104\sleep2-r1\`. The sleep2 (r0) `recovery.img`
was deleted after r1 verified.

## 13. Sol R2 (on `a7b6c20f7`) and r2

Sol R2 resolved R1-S2, S3, S4, S6, S7, S8, S9 and S11, and its rerun of the model gave
2,090,539/0. Three items remained; all are fixed on top of `a7b6c20f7`. Line numbers are at
`7db835a48`.

| # | Fix (file:line) |
|---|---|
| S10 blocker | `cal_vclk_gate_recalc_rate()` (`clk-exynos9810-composite.c:1590`): a tagged gate reads its parent mux under `vclk_pd_lock`, and the parent rate recorded at the fence while the domain is off (`:1608`). `cal_vclk_set_rate()` (`:1628`) holds `vclk_pd_lock` from the fence check through `cal_clk_setrate()` (same order as enable: `vclk_pd_lock`, then `vclk->lock`). Tagging refuses DFS/QACTIVE vclks, whose ops are outside the fence (`:1402`). |
| S1 | `dp_domain(off)` calls `dp_dma_idle()` first (`dpu_power.c:633`, `:668`); this also covers the screen-on unwind. It requires DECON RUN_STATUS 0 and IDMA/DPP `OP_STATUS` idle on all six channels (`dp_dma_busy()`, `:614`; 4.9 `dpp_reg_wait_idle_status()`), polling every 10 µs for up to 20 ms. A channel still busy gets the 4.9 IDMA software reset (`IDMA_SRSET`) while still translated, then one more wait. If still busy, the domain off is refused: SysMMU translating, domain on, screen off FAILED and retried. The decision is `e9810_dp_dma_idle()` in the model header. |
| S5 | `dp_suspend()` (`:1133`) returns -EBUSY when the screen off is refused for want of calibration. `dpu_power_suspend()` aborts the system suspend with `system suspend ABORTED: the screen cannot go off yet (no panel calibration); retried while awake` (`:1167`). The retry is rescheduled at once and `suspended_on` cleared, since no resume callback follows. |
| model finds | The unwind now always stops DECON (`exynos9810-display-model.h:52`; `dp_decon_stop()` is a no-op when stopped): a screen on from FAILED could find DECON still running after a timed-out stop. `dpu_power_set(on)` from FAILED takes everything down first, as the retry does (`dpu_power.c:1116`). |

**Clock-op audit (S10).** The tagged clocks are `UMUX_CLKCMU_DPU_BUS` (`vclk_ops`) and the seven
`GATE_DPU*`/`GATE_SYSMMU_DPUD*` (`vclk_gate_ops`, parent the UMUX).

| Op | Fenced / no hardware |
|---|---|
| `enable`, `disable` | fenced (recorded, applied at the release); for a QCH gate, no CMU access at all |
| `is_enabled` | fenced |
| `recalc_rate` | fenced (UMUX: its own record; gates: the parent's record) |
| `set_rate` | lock held across the check and the write |
| `round_rate` | arithmetic only |
| `determine_rate`, `get_parent`/`set_parent` (single parent), `get_phase`/`set_phase`, duty, `recalc_accuracy`, `debug_init` | none provided |

The clk core debugfs (`clk_summary`, `clk_dump`, per-clock rate/enable files) reaches only
`is_enabled` and `recalc_rate` (`CLK_GET_RATE_NOCACHE`). `CLK_IGNORE_UNUSED` keeps them out of
`clk_disable_unused`, and `cal_vclk_qch_init()` runs only at registration, with the domain on.

**Model** (`display-model-test.sh`): it now has outstanding DMA after a timed-out DECON stop or a
busy channel, the DMA-idle gate, and system suspends aborted by a refused first off. New
invariants: never a SysMMU bypass with a fetch outstanding, and never asleep with the screen lit.
Result: 2,407,828 checks, 0 failures; 40 runs per level with 1,638 DMA-busy refusals and 38 aborted
suspends. `e9810-sleep-test.sh`: 125/0. `panel-brt-test.sh`: 198/0.

**r2 build and artifacts (packed at `26d30a457`):**
- Full Image builds with 0 warnings outside vendor `bcmdhd_101_16`; W=1 is clean on all touched
  objects.

| Artifact | sha256 |
|---|---|
| Image (`/mnt/ssd/sleep2/ko-r2`) | `7e5358292dc52632722ec84467529422a826e6e47156b5a62c0c2dae03f8bf96` |
| config, DTBs | unchanged |
| gekko `rom-ram/pack-romram-sleep2-r2/recovery.img` | `31ac5a7c941206b7a4cd36b675f0f832ac89569c9e9892e66e6837d3ca0fff41` |
| `manifest.json` | `9db1f1777227cb8dbf1ba4d524acfb616f1e0d8a7f47f08c44e3715d43c62521` |

Copy with `SHA256SUMS` and `PROVENANCE.txt`: `C:\Users\Patrick\tools\trial-romram-20261104\sleep2-r2\`.
The r1 `recovery.img` was deleted after r2 verified.

## 14. Sol R3 (APPROVED at `d22c984de`) and r3

Sol R3 approved sleep-2 and confirmed R1-S10 resolved; the IDMA reset write matches 4.9 and is
skipped while DECON runs. Two rare-path nits were fixed on top of `d22c984de`, as the owner rule
requires. Line numbers are at `7ee03fa00`.

| # | Fix (file:line) |
|---|---|
| R3-S1 | The DMA verdict of the teardown is kept (`dp_set_dma_busy()`, `dpu_power.c:671`, set from the idle check `:689`, cleared whenever the domain is seen off `:781`) and passed to the SysMMU driver (`exynos_iommu_master_dma_busy()`, `exynos-iommu.c:2255`). While it is set, the SysMMU runtime suspend refuses with -EBUSY instead of the bypass write (`:1288`). Its system suspend goes through `pm_runtime_force_suspend()`, so it refuses too, and the system suspend aborts even if it gets that far. `mpd_off` (registers gone) still takes precedence. `dp_suspend()` (`dpu_power.c:1228`) aborts the system suspend on DMA busy with the domain powered, as on a refused off (`e9810_dp_suspend_abort()`, `:1238`; log `:1266`), keeps translation, and schedules the recovery retry. |
| R3-S5 | `calib_pending` is set on a refused first off (`:809`) independently of `want_on`. With the screen wanted on, the retry recovers the calibration alone (`dp_calibrate()`, `:1092`; retry branch `:1178`). `dp_schedule_retry()` (`:1132`, `e9810_dp_retry_needed()`) keeps one deadline per backoff step (`retry_at`), which survives the cancellation by a suspend attempt. While a recovery that blocks sleep is pending (calibration or DMA busy), the `dpu-display-recovery` wakeup source (`:1412`) is held until 200 ms after that retry (`:1150`). Autosleep, or Android's suspend service waiting on `wakeup_count`, then waits instead of retrying the suspend every 0.5 s against the refusal. The source is relaxed when nothing is pending. |

**Model** (`display-model-test.sh`): it now runs time-stamped events, with the retry work firing at
its deadline. Suspend attempts arrive from two event kinds and are held off while the wakeup source
is armed. The SysMMU (supplier) system suspend follows the DECON-F one: it skips with `mpd_off`,
refuses on the DMA verdict, and otherwise bypasses. New invariants:
- no SysMMU suspend bypass with DMA outstanding;
- a suspend attempt never moves the retry deadline;
- at most one suspend abort per pending recovery;
- every abort leaves the wakeup source armed;
- a pending calibration always has a retry, and it is recovered once failures stop.

The model found a stale DMA verdict surviving a domain off. With it, every suspend attempt would
have aborted with no retry and no wakeup source; it is fixed by clearing the verdict when the domain
is seen off and aborting only while powered. Result: 3,078,589 checks, 0 failures; 40 runs per level
with 903 suspend aborts, 840 suspend attempts held off and 32 calibration retries.
`e9810-sleep-test.sh`: 125/0. `panel-brt-test.sh`: 198/0.

**r3 build and artifacts (packed at `c666b9c88`):**
- Full Image builds with 0 warnings outside vendor `bcmdhd_101_16`; W=1 is clean on all touched
  objects.

| Artifact | sha256 |
|---|---|
| Image (`/mnt/ssd/sleep2/ko-r3`) | `9663bae752047702f0d0816c0e1dafdf2e75152337c56dd95387981b4d369063` |
| config, DTBs | unchanged |
| gekko `rom-ram/pack-romram-sleep2-r3/recovery.img` | `1812eec85075b3b588fe0b42984fe590f72bfcdaff15fd4bf394cd7b37c18ed0` |
| `manifest.json` | `2d2198648805d0e3a9288783e826a84d942b6811d446f20f9e32a7503ac64e42` |

Copy with `SHA256SUMS` and `PROVENANCE.txt`: `C:\Users\Patrick\tools\trial-romram-20261104\sleep2-r3\`.
The r2 `recovery.img` was deleted after r3 verified.
