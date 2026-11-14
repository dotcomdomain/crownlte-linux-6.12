# crownlte 6.12: audio stage A3, CS47L93 codec probe (owner gate G1)

Design: gekko `roadmap/audio-design.md` section 5 "A3" (also 1.2, 2 item 6,
3.3 R4, 4.1 PMIC, 4.3 PMIC rule, 4.4 G1, 6). Branch `crownlte-audio-a3`.
Build only; not run on the phone. Sol R1 on 85356ab11: CHANGES (H1, M2),
fixed in fix round 1. Sol R2 on 911c73489: CHANGES (M1, M2), fixed in
fix round 2 (section 14); fix round 2 not re-reviewed yet.

Owner decision 2026-11-14 ("Yes to all"): **G1 approved**: one PMIC write
class, S2MPS18 LDO34 (codec DCVDD 1.2 V) enable bits only, vsel checked,
as 4.9. G2-G5 are approved too but do not apply to A3: the amps stay
unbound and untouched (no MAX98512 write), the codec outputs stay off,
nothing is audible, `/efs` is never written.

A3 brings the Cirrus CS47L93 up through the **mainline madera MFD core**
(`drivers/mfd/madera-core.c`, `madera-spi.c`, `cs47l92-tables.c`) on SPI
USI01, powers its DCVDD rail only through a new exact-rail entry in the
sealed ACPM write policy, and checks it with a one-shot self-test. The
audio A2 self-test (ABOX firmware boot) stays in the same vehicle as the
regression check.

## 1. Merge (branch base)

`crownlte-audio-a3` = `crownlte-integration-7` b4ed32146 (hardware-tested
baseline, `integration-7.md`) + merge of `crownlte-audio-a2c` 1b8b9a577
(A2 PASS on hardware 2026-11-14, pack eb17a003). Merge commit 652641619.

Merge base: `crownlte-suspend-s0` 60774ac87. The audio line forks from an
older `crownlte-bt` (e57473e08), whose Wi-Fi and BT commits are the same
commits int7 already contains, so they merge without changes. int7 keeps
its BT driver/DT and the bcmdhd FORTIFY fix (f1e9e52b4); the audio side
never touched `wl_cfg80211.h`. 17 files differ from int7 after the merge
(the audio A1/A2 drivers, headers, docs, the A2 SysMMU hooks in
`exynos-iommu.c`, the diagnostic-restart emergency entry points, the A1
diag DTS, the disabled A2 nodes in `exynos9810-crownlte-clocks.dtsi`).

Conflicts (2):

| File | int7 side | audio side | Resolution |
|---|---|---|---|
| `arch/arm64/boot/dts/exynos/Makefile` | C2 drill, suspend S0, BT diag DTBs | A1 diag DTB | both kept |
| `drivers/i2c/busses/i2c-exynos5.c` | `samsung,no-bus-recovery` (233829a14, s2dos05 diag: stuck bus fails the transfer, never clocked free) | A1 read-only mode; `exynos5_i2c_bus_check()` became an `int` check called from `exynos5_i2c_message_start()` | the A1 file plus the int7 field, its probe read, the LOSE check before the transfer in `exynos5_i2c_xfer_msg()`, and `return 0` for `no_bus_recovery` in `exynos5_i2c_bus_check()` placed after the A1 block (A1 mode still refuses a stuck bus with -EBUSY; a no-bus-recovery bus never gets recovery clocks). No DT node sets both |

Auto-merged with both sides, read: `drivers/soc/samsung/exynos-usi.c`
(int7 `fixed_i2c`/`no_sw_conf` readback, audio A1 bus latch/guard calls in
`exynos_usi_probe()`: separate hunks; both paths unchanged).

Cherry-pick: `spi: s3c64xx: exynos9810 compatible` (419b58581 = 94619e50b
from `crownlte-sensors-s1`, unchanged, so the two lines merge cleanly
later): `samsung,exynos9810-spi` with the Exynos850 port config (64-byte
FIFO, V2 level fields, clk_div 4, CMU clock).

## 2. What A3 adds

| Commit | Content |
|---|---|
| 419b58581 | SPI compatible (above) |
| 9aa0b1c38 | `acpm_mfd.h/.c`, `s2mps18-acpm.c`: LDO34 exact-rail policy entry (section 3) |
| 6be466230 | `drivers/soc/samsung/exynos9810-audio-a3.c`, Kconfig `EXYNOS9810_AUDIO_A3`: the DCVDD regulator and the A3 self-test |
| 73b87a34e | `exynos9810-crownlte-romram-audio-a2.dtsi`, `-audio-a3.dtsi`, `exynos9810-crownlte-romram-v23a-int7-audio-a3.dts` |
| ab4a040c3 | `arch/arm64/configs/crownlte-audio-a3.config` |
| 85356ab11 | this file |
| e09f92bf6, 47a2587ee, ca71159a4 | fix round 1 (section 14) |
| 1106b87c1, 15c7fa188 | fix round 2 (section 14) |

No mainline SPI or regulator-core code is changed. Mainline madera is
changed in one place (fix round 1): `madera_runtime_suspend()` returns a
failed DCVDD disable instead of ignoring it.

### 2.1 Why the mainline madera core, and only the core

The design picks mainline madera for the codec (same register map, the
CS47L92 silicon ID 0x6371 covers CS42L92/CS47L92/CS47L93). A3 builds only
the MFD core (`MFD_MADERA`, `MFD_MADERA_SPI`, `MFD_CS47L92`) and what it
selects (`PINCTRL_MADERA`/`PINCTRL_CS47L92`, `MADERA_IRQ`). Not built:
the cs47l92 ASoC codec (`SND_SOC` off, `CONFIG_SOUND` off), madera GPIO,
MICSUPP and LDO1 regulators (they depend on `SND_SOC`), extcon. The
CS47L92 patch tables are identical in 4.9 and 6.12 (38 16-bit and 28
32-bit writes, compared entry by entry).

The design's A3 card items (`/proc/asound/cards`, the 16 PCM links,
`tinymix` control diff) need the ABOX ASoC import and the machine driver,
which do not exist yet (A2 is a boot-test extract, not an ASoC component).
They move to A5. A3 proves the codec bus, reset, rail and identity.

### 2.2 Differences from the 4.9 madera probe

4.9 (`/root/crownlte-hid-kernel/drivers/mfd/madera-core.c`) does the same
core sequence (reset asserted, DCVDD on, reset released, boot wait, ID,
BOOT_DONE ack, patch, CLOCK_32K_1 = ENA | MCLK2, 100 ms autosuspend,
runtime suspend = DCVDD off with reset left high, resume = reset, DCVDD,
release, boot wait, cache sync). 4.9 additionally writes
`MADERA_CTRL_SCRATCH` = 0xA5 (Samsung addition, CS47L92/93), the MICBIAS
configuration from pdata (`madera_configure_micbias()`), and waits 20 ms
after every DCVDD disable (notifier). A3 does none of these writes; the
20 ms is kept as the regulator's `off_on_delay` (minimum off time before
the next enable). Mainline asserts reset with the raw line value (0 =
reset), as 4.9 with the DT flag 0.

## 3. LDO34 in the sealed ACPM write policy (G1)

Pattern: the touch rails (`power-gates.md` section 1) and the LDO37 entry
of `crownlte-sensors-s1` (02c071d82), implemented separately here (no
LDO37 code in this branch: nothing else on the PMIC becomes writable).

Values, checked against 4.9 and the PMIC map:

| Item | Value | Source |
|---|---|---|
| register | L34CTRL = 0x6b | `s2mps18-private.h:141` `S2MPS18_PMIC_REG_L34CTRL` |
| enable field | bits 7:6, mask 0xc0 | `S2MPS18_ENABLE_MASK` (0x03 << 6) |
| voltage | LDO34 = `_LDO(_MIN1)` 700000 uV + `_LDO(_STEP1)` 12500 uV/code: 1.2 V = **vsel 0x28** | `s2mps18.c:532`, `s2mps18-private.h:241,247` |
| on value | **0xc0**: the LDO34 DT node has no `regulator-initial-mode`, so `opmode[LDO34]` stays `enable_mask` (0xc0); `s2m_enable()` = update(0x6b, 0xc0, 0xc0) | `s2mps18.c:1183`, `:153-163`; DT49 LDO34 9107 |
| off value | 0x00 (`s2m_disable_regmap()`) | `s2mps18.c:166-183` |
| hardware state | A1 on 6.12: L34 = 0x28 (1.2 V, off), L33 = 0xec (1.8 V, on, mode 11) | `audio-a1.md` hardware result |
| LDO33 | L33CTRL 0x6a, `_MIN1`/`_STEP2`: vsel 0x2c = 1.8 V, initial mode 3 -> 0xec | `s2mps18.c:530`, DT49 LDO33 |

DT opt-in: `samsung,codec-rail-update` on `s2mps18-pmic` seals
`policy.codec_rail = 1` (log: `write policy sealed: ... codec_rail=1`).
Then, and only then, `exynos_acpm_update_reg()` passes exactly:

| Request | Precondition (PMIC reads under the codec-rail mutex) | Postcondition |
|---|---|---|
| FUNC_UPDATE type 1, reg 0x6b, val **0xc0**, mask 0xc0 (LDO34 on) | 0x6b vsel (bits 5:0) == 0x28 and mode 00 or 11; **0x6a == 0xec** (LDO33 up first, as 4.9 enables AVDD/DBVDD1 before DCVDD); fewer than **2** earlier "on" requests in this boot | read 0x6b back == 0xe8, else -EIO |
| FUNC_UPDATE type 1, reg 0x6b, val **0x00**, mask 0xc0 (LDO34 off) | 0x6b vsel == 0x28 and mode 00 or 11 (no LDO33 check, no count) | read 0x6b back == 0x28; the whole off is retried (below) |

**Off is established, not just requested** (fix round 1). The "off
sequence" is up to `ACPM_MFD_CODEC_OFF_TRIES` = 3 rounds (1-2 ms apart),
each: read 0x6a/0x6b with the vsel/mode check; done if 0x6b already reads
0x28; else update(0x6b, 0x00, 0xc0) and read back 0x28. It runs for every
off request, and also after an "on" whose request was sent (so the
firmware may have applied it) but whose reply or read-back failed; that
"on" still returns its error. Off rounds never count against the 4-on
limit and only ever send value 0x00, so recovery is neither blocked by
the limit nor a way around it. If no round confirms 0x28 (or the
vsel/mode check fails, in which case nothing is sent), the transport logs
`codec rail: LDO34 off NOT confirmed (...)` and latches the rail
**unconfirmed** for the boot: every later "on" is refused, off requests
keep trying, and `exynos_acpm_mfd_codec_rail_unsafe()` returns true.

**Off-to-on interval in the transport** (fix round 2). The recovery off
after a failed "on" never passes through the regulator core, so the
core's `off_on_delay` (20 ms, `rdev->last_off`) cannot see it. The
transport therefore records the time of every confirmed off (any off
request, the recovery off, and an off that found 0x6b already 0x28) and
makes every "on" wait, under the codec-rail mutex and before its
precheck, until `ACPM_MFD_CODEC_OFF_ON_US` = 20000 us have passed (4.9
`madera_dcvdd_notify()`); it logs `codec rail: LDO34 on waits N us`. The
regulator core's `off_on_delay` stays as a second guard.

Everything else stays refused: any other register, value or mask,
FUNC_WRITE/BULK_WRITE to TOP/PMIC. The firmware RMW with mask 0xc0 cannot
change bits 5:0 (APM 0x5064, `g3d-power-domain.md`), and the vsel field is
never sent. Each request logs
`ACPM-MFD: codec rail update reg=0x6b val=0x.. mask=0xc0 0x6a=0x.. 0x6b 0x.. -> 0x.. from <caller>: <ret>`.

The limit is 4 "on" per boot (r4; it was 2 until the r3 hardware run,
2026-11-14, which showed that the madera probe itself takes two: the
power-on reset + ID read, then a runtime resume while it registers its
children). The self-test's resume is the third, and one is spare. A
fifth "on" (any other runtime resume of the codec) is refused: the codec then stays suspended with
DCVDD off, which is safe. A4 will need a larger limit (every playback
resumes the codec) and its own review.

## 4. Driver: `drivers/soc/samsung/exynos9810-audio-a3.c`

### 4.1 `samsung,exynos9810-codec-dcvdd` (regulator `vdd_codec_1p2`)

- Probe: `exynos9810_abox_a2_guard()` first (the A2 gate armed and
  verified the CL0 watchdog deadline; defers until then, refuses if the
  gate refused). Then the sealed policy must allow `codec_rail`
  (-EAGAIN -> defer; anything else -> refuse). Reads 0x6a and 0x6b and
  registers only if L33 == 0xec and L34 has vsel 0x28 with mode 00/11.
  DT constraints must be exactly 1.2 V, not always-on, not boot-on.
- Ops: `enable` = update(0x6b, 0xc0, 0xc0), `disable` = update(0x6b,
  0x00, 0xc0), `is_enabled` = read 0x6b. Fixed 1.2 V (`n_voltages` 1, no
  set_voltage). `enable_time` 5 ms (DT `regulator-enable-ramp-delay`,
  4.9), `off_on_delay` 20 ms (4.9 notifier).
- After a failed enable or disable: if the transport confirmed LDO34 off,
  the op just fails (madera probe fails / resume fails / the codec stays
  active, regulator accounting matches the hardware). If off is **not**
  confirmed, `a3_fail_trial()` ends the boot through the guarded path of
  A2 (`a2_end_left_running()`): CL0 watchdog final stop (the SoC resets
  within the watchdog timeout), else the diagnostic emergency restart
  from a work item (none of the regulator/madera locks held there, no
  device shutdown), else `orderly_reboot()`. Once per boot.
- Shutdown (fix round 2): always the transport's bounded, verified off,
  without a separate first read (the off sequence reads first, sends
  nothing if 0x6b already reads 0x28, and retries read failures). Logs
  `shutdown: codec DCVDD (LDO34) off confirmed` or `... off NOT confirmed
  (<err>)` (plus the transport's `off NOT confirmed` line and latch); the
  reboot is already under way. Skipped only if the regulator never
  registered (then LDO34 was never switched). `suppress_bind_attrs`.
- `madera_runtime_suspend()` (mainline, changed in fix round 1) now
  returns the `regulator_disable()` error: the regmaps go back live, the
  caches are not dirtied, and the device stays runtime-active with the
  error recorded by the PM core, instead of claiming "suspended" while
  DCVDD may be on.
- Without it the madera probe defers on `DCVDD-supply` and the codec
  stays in reset (gpg1-0 low).

### 4.2 `samsung,exynos9810-audio-a3` (self-test, 115 s)

Delayed work at `samsung,audio-a3-selftest-ms` (20-300 s allowed). Writes
nothing itself; every write in it is the madera runtime resume/suspend.

1. A2 guard again (deadline still armed, >= 20 s margin) -> else `guard`.
2. Find the SPI device of `samsung,codec`; must be bound to `madera`
   (device lock held for the whole test) -> else `codec-not-bound`.
3. Read 0x6a/0x6b: must be 0xec / 0x28 with the codec runtime-suspended
   (proves probe -> autosuspend -> DCVDD off) -> else `codec-not-off-before`.
4. `pm_runtime_resume_and_get()` = madera resume: reset low, LDO34 on
   (#2), reset high, boot wait, BOOT_DONE ack, register cache sync (patch
   + CLOCK_32K_1 again) -> else `resume`. 0x6b must read 0xe8.
5. Reads with the register cache bypassed (hardware values): ID 0x0000 ==
   0x6371, revision 0x0001 == the probe's, `IRQ1_RAW_STATUS_1` BOOT_DONE
   set; then the enable bits that must all read 0: TONE_GEN_1 (tone 1/2),
   SYSCLK_1, ASYNCCLK_1, DSPCLK_1, OUTPUT_SYSCLK (OPCLK), FLL1/FLL2
   CTRL_1, MIC charge pump, MICBIAS1/2 and the child biases 1A-1D/2A-2D,
   INPUT_ENABLES, OUTPUT_ENABLES_1, AIF1 TX/RX enables. CLOCK_32K_1 is
   logged (expected 0x0041, the probe write).
6. `pm_runtime_put_autosuspend()`, wait up to 2 s for runtime suspend,
   0x6b must read 0x28 -> else `dcvdd-not-off-after`.
7. Rail not latched unconfirmed -> else `rail-unconfirmed`; exactly 2
   "on" requests in the boot -> else `ldo34-on-count`.

Result in the log and in `/sys/devices/platform/audio-a3/a3_result`.

## 5. DT: `exynos9810-crownlte-romram-v23a-int7-audio-a3.dts`

```
#include "exynos9810-crownlte-romram-v23a-int7.dts"
#include "exynos9810-crownlte-romram-audio-a2.dtsi"   (A2: gate, ABOX SysMMU, ABOX)
#include "exynos9810-crownlte-romram-audio-a3.dtsi"   (A3)
model = "... integration 7 + audio A2/A3 (C2 off)"
cpuidle: /delete-property/ samsung,c2-boot-cpus, c2-arm-delay-ms, c2-quarantine-trial-token
```

The A2 dtsi is the block of `panel-bright-work/dtb/romram-audio-a2-gen.py`
(the hardware-passed A2 DTB 18fb1b41) as an in-tree file. Checked: the
three A2 nodes of the A3 DTB and of 18fb1b41 are identical, with phandle
cells resolved to node paths.

Semantic diff against the int7 DTB 55c7e4ef (both compiled dts->dts, so
phandle references print as paths/labels; this tree rebuilds 55c7e4ef
byte for byte). Every difference:

1. `/model`: integration 7 -> "integration 7 + audio A2/A3 (C2 off)".
2. `/aliases`: + `spi2 = "/soc@0/usi@104700c0/spi@10470000"` (4.9 `spi2`;
   SPI bus number 2, device `spi2.0`).
3. + `/abox-a2` (A2 gate: deadline 700000 ms, self-test 60000 ms, PMU,
   5 AUD clocks).
4. + `/audio-a3` (`samsung,exynos9810-audio-a3`, codec phandle, A2 guard,
   self-test 115000 ms).
5. + `/codec-avdd-1p8` (`regulator-fixed` "vdd_pmic_codec_1p8" 1.8 V,
   always-on, boot-on, no GPIO: stand-in for LDO33, no hardware access).
6. + `/codec-dcvdd` (`samsung,exynos9810-codec-dcvdd` "vdd_codec_1p2"
   1.2 V, enable ramp 5000 us, A2 guard).
7. `/s2mps18-pmic`: + `samsung,codec-rail-update`.
8. + `/soc@0/abox@17c50000` (A2 ABOX boot test, as 18fb1b41).
9. `/soc@0/cpuidle@14070000`: - `samsung,c2-arm-delay-ms`,
   - `samsung,c2-boot-cpus`, - `samsung,c2-quarantine-trial-token`
   (`memory-region = <&c2_quarantine>` kept).
10. + pin groups in `pinctrl@10430000`: `spi2-bus-pins` (gpp0-6/5/4, func
    2, pud 0, drv 0) and `spi2-cs-pins` (gpp0-7, func 1, pud 3, drv 0), the
    4.9 `spi2-bus` / `spi2-cs` values.
11. + `/soc@0/syscon@1041100c` (PERIC0 USI01 SW_CONF, 4.9 `usi@1041100c`).
12. + `/soc@0/sysmmu@17e00000` (A2 ABOX SysMMU, as 18fb1b41).
13. + `/soc@0/usi@104700c0` (USIv2 wrapper, mode SPI, clocks GATE_USI01
    0xcb / USI01 0xde, no clkreq-on) with `spi@10470000`
    (`samsung,exynos9810-spi` + exynos850 fallback, SPI 400 level, clocks
    "spi"/"spi_busclk0" = 0xcb/0xde, pins above, `cs-gpios` gpp0-7 active
    low, no dmas = PIO) and `codec@0` (`cirrus,cs47l93`, 25 MHz, AVDD/
    DBVDD1/CPVDD1 = codec-avdd-1p8, CPVDD2/DCVDD = codec-dcvdd,
    `reset-gpios` gpg1-0 flags 0, `controller-data`
    `samsung,spi-feedback-delay = <1>`).

Unchanged: `/reserved-memory/c2-quarantine@ff607000` (4 KB, no-map) and
`snapshot-after-pstore@fed18000` size 0x8ef000, so the C2 record page
stays reserved and the record is read and kept, but no C2 session is
opened in this pack: a failed audio trial cannot leave the record
unclean. In the raw decompile only phandle numbers move in addition (new
labelled nodes); the semantic diff shows every reference resolves to the
same node.

Codec node choices: **no `interrupts`** (no madera IRQ chip and no host
IRQ in A3; the 4.9 cell type 0 vs madera's level-low is an open point for
A4/A5); **no pinctrl** (the 4.9 `cs47l93-gpio-defaults` would write codec
GPIO config through pinctrl-madera; the AP-side codec-reset/codec-irq
groups are left as SBoot set them, gpiod drives the reset line);
**no `cirrus,*` pdata** (read only by the codec/extcon drivers, not built).
Chip select: 4.9 used the hardware nSS (gpp0-7 func 2) in manual mode;
mainline spi-s3c64xx has only automatic nSS for this port type, which may
drop between the address and data transfers of one register read, so the
CS is a GPIO held for the whole message (4.9's own `spi2-cs` group).

## 6. Config: `arch/arm64/configs/crownlte-audio-a3.config`

Full `.config` = int7 config (708df60c) + `EXYNOS9810_ABOX_A2` +
`SPI`, `SPI_MASTER`, `SPI_S3C64XX`, `REGULATOR`, `REGULATOR_FIXED_VOLTAGE`,
`MFD_MADERA`, `MFD_MADERA_SPI`, `MFD_CS47L92`, `EXYNOS9810_AUDIO_A3`,
then `olddefconfig`. `scripts/diffconfig` against int7, every `y`:

| Option | Why |
|---|---|
| `EXYNOS9810_ABOX_A2` | A2 regression (as the A2c config) |
| `EXYNOS9810_AUDIO_A3` | this stage |
| `SPI`, `SPI_MASTER`, `SPI_S3C64XX` | USI01 SPI controller (CONFIG_SPI was off in int7) |
| `MFD_MADERA`, `MFD_MADERA_SPI`, `MFD_CS47L92` | mainline codec core |
| `MADERA_IRQ`, `PINCTRL_MADERA`, `PINCTRL_CS47L92`, `REGMAP_IRQ`, `REGMAP_SPI`, `GENERIC_PINCONF` | selected by the above |
| `REGULATOR`, `REGULATOR_FIXED_VOLTAGE`, `LINEAR_RANGES` | regulator core (was off in int7) for DCVDD / AVDD |
| `NET_VENDOR_ADI` | menu default that appears with SPI, no driver |

All other new lines are `n` (SPI and regulator drivers that become
visible). `EXYNOS9810_AUDIO_A1`, `GPIO_MADERA`, `SPI_SPIDEV`,
`REGULATOR_USERSPACE_CONSUMER`, `SND_SOC`/`SOUND` stay off.

**`CONFIG_REGULATOR=y` is new for this tree.** The int7 DTB has no
`*-supply` property and no regulator node, so every other built-in
consumer that calls `regulator_get()` now gets the dummy regulator
(`supply ... not found, using dummy regulator`) instead of the
CONFIG_REGULATOR=n stub (NULL); `regulator_get_optional()` still returns
-ENODEV. Built-in users (undefined `regulator_*` symbols in the object
files of this build): `exynos_adc` (`devm_regulator_get("vdd")`, and
`regulator_get_voltage()` only for the IIO scale: -EINVAL from the dummy
as from the stub), `dwc3-exynos` (`vdd33`, `vdd10`), `phy-exynos5-usbdrd`
(bulk supplies): dummy regulators, plus one `using dummy regulator` line
each. `simplefb`, the OPP core, `phy-core` and Mali use
`regulator_get_optional()` (unchanged). UFS (`ufshcd`, `ufs-exynos9810`)
only gets a regulator for a DT `*-supply`, and there is none (unchanged).
`mfd-core` registers supply aliases for the madera children (no hardware).
The only registered regulators are `regulator-dummy`,
`vdd_pmic_codec_1p8` (fixed, always-on, no ops) and `vdd_codec_1p2`.
The late cleanup at 30 s can only touch `vdd_codec_1p2`, and only if it
were on without a user (it is off after the codec autosuspends).

## 7. Every hardware write in an A3 boot, and its guard

Besides everything int7 and A2 write (unchanged; `integration-7.md`
section 5, `audio-a2c.md`):

| When | Write | Guard |
|---|---|---|
| boot, exynos-usi probe | PERIC0 SYSREG 0x1041100c SW_CONF = SPI (0x2); USI01 USI_CON reset bit cleared | as 4.9 USI driver (`usi_v2_mode = "spi"`); readback checked, else the SPI child is not populated |
| boot, spi-s3c64xx probe | SPI controller init (INT_EN 0, mode/channel regs, CS_REG); clock rate request 25 MHz x 4 on USI01 | controller-local; no device selected |
| boot, pinctrl | gpp0-4/5/6 func 2 pud 0; gpp0-7 func 1 pud 3 | 4.9 pin groups |
| boot, spi core | gpp0-7 (CS) driven inactive (high) | |
| boot, madera probe | gpg1-0 (codec reset) output low (already low: A1) | 4.9 `GPIOD_OUT_LOW` |
| boot, madera probe | **PMIC 0x6b 0x28 -> 0xe8 (LDO34 on #1)** | A2 guard (deadline) before the regulator exists; sealed policy: vsel 0x28 + mode, LDO33 0xec, on-count < 2, readback 0xe8 |
| boot, madera probe | gpg1-0 high (reset released), 2-3 ms | mainline/4.9 order: after DCVDD |
| boot, madera probe | SPI reads only until the ID matches 0x6371 (boot-done poll, ID) | unknown ID -> reset low, LDO34 off, no codec write |
| boot, madera probe | codec IRQ1_STATUS_1 = BOOT_DONE_EINT1 (W1C ack) | after a matching ID (also written after a boot timeout, as mainline/4.9) |
| boot, madera probe | CS47L92/93 register patch: 38 16-bit + 28 32-bit writes (`cs47l92-tables.c`, = 4.9) | after a matching ID |
| boot, madera probe | CLOCK_32K_1: CLK_32K_ENA, source MCLK2 (= 4.9) | |
| boot +100 ms, runtime suspend | **PMIC 0x6b 0xe8 -> 0x28 (LDO34 off)** | policy: vsel + mode, readback 0x28, up to 3 rounds; unconfirmed -> rail latched, madera stays active, trial ends via the watchdog |
| only after a sent but unconfirmed "on" | **PMIC 0x6b off sequence** (value 0x00 only) | same as an off; does not count as an "on" |
| 115 s, self-test resume | gpg1-0 low; **LDO34 on #2**; gpg1-0 high; BOOT_DONE ack; cache sync = the patch + CLOCK_32K_1 again | as above; the self-test itself only reads |
| ~115.1 s, runtime suspend | **LDO34 off** | as above |
| shutdown | LDO34 off sequence (no write if it reads off) | policy, 3 rounds, read failures retried, unconfirmed off logged |
| any "on" | none extra: waits until 20 ms after the last confirmed off | transport off-to-on interval |

Never written: any other PMIC register (LDO33, BUCKs, IRQ masks, ...),
any codec output/input/clock/FLL/tone/micbias enable (read back as 0 in
the self-test), codec GPIOs, MICVDD, MAX98512 (no driver, HSI2C18 node
disabled), ABOX UAIF pins, `/efs`. The codec has no MCLK (no FLL/SYSCLK
enabled; CLKOUT0 untouched), so no audio path can run.

## 8. Expected lines (PASS)

Boot (order may interleave):

```
ACPM-MFD: write policy sealed: rtc_reg_mask=... g3d_rail=1 touch_rails=1 codec_rail=1 (TOP/PMIC/other writes always refused)
s2mps18-acpm s2mps18-pmic: S2MPS18 chip id ... codec LDO34 requests allowed; TOP/PMIC writes refused, no regulators registered
exynos-usi 104700c0.usi: USIv2 configured: sw_conf=00000002 con=00000000 option=...
exynos9810-abox-a2 abox-a2: audio A2 gate open: watchdog deadline 700000 ms, self-test at ~60000 ms on CPU1
exynos9810-codec-dcvdd codec-dcvdd: audio A2 guard: watchdog deadline 700000 ms armed, pd-aud on, AUD clocks held: allowed at N ms
exynos9810-codec-dcvdd codec-dcvdd: codec rails at probe: L33CTRL 0x6a=0xec (1.8 V on) L34CTRL 0x6b=0x28 (1.2 V off)
exynos9810-codec-dcvdd codec-dcvdd: codec DCVDD vdd_codec_1p2 (S2MPS18 LDO34, fixed 1.2 V) registered: ...
madera spi2.0: Missing MCLK2, requires 32kHz clock
ACPM-MFD: codec rail update reg=0x6b val=0xc0 mask=0xc0 0x6a=0xec 0x6b 0x28 -> 0xe8 from ...: 0
madera spi2.0: CS47L93 silicon revision <n>
madera-irq madera-irq: Invalid IRQ: 0          (expected: A3 has no codec IRQ; the IRQ child does not bind)
ACPM-MFD: codec rail update reg=0x6b val=0x00 mask=0xc0 0x6a=0xec 0x6b 0xe8 -> 0x28 from ...: 0   (~100 ms later)
exynos9810-audio-a3 audio-a3: audio A3 self-test armed for ~115000 ms (codec /soc@0/usi@104700c0/spi@10470000/codec@0); ...
```

A2 regression (60-95 s), unchanged from `audio-a2c.md` section 4:

```
audio selftest A2: PASS boots=2 version=CRL0 boot_ms_max=N faults=0 sinks=0 fw_faults=0 ipc_rx=N pd_cycles=1 dsp=off(STATUS=0x20000 OPTION=0x0)
```

A3 (115 s):

```
audio selftest A3: start at 115xxx ms boot time
exynos9810-audio-a3 audio-a3: audio A2 guard: ... allowed at ...
audio selftest A3: codec spi2.0: CS47L93 silicon revision <n> (madera probe at boot)
audio selftest A3: before: L33 0x6a=0xec L34 0x6b=0x28 runtime suspended, LDO34 on requests so far 1
ACPM-MFD: codec rail update reg=0x6b val=0xc0 ... 0x6b 0x28 -> 0xe8 ...: 0
audio selftest A3: id 0x6371 rev <n> IRQ1_RAW_STATUS_1 0x.... (BOOT_DONE set)
audio selftest A3: R0x0020 TONE_GEN_1    = 0x.... (enable bits 0x0003: clear)
... (16 registers, all "clear")
audio selftest A3: R0x0100 CLOCK_32K_1   = 0x0041 (probe write: CLK_32K_ENA | MCLK2)
ACPM-MFD: codec rail update reg=0x6b val=0x00 ... 0x6b 0xe8 -> 0x28 ...: 0
audio selftest A3: PASS dcvdd=on->off l33=0xec l34=0x28/0xe8/0x28 id=0x6371 rev=<n> outputs=off ldo34_on=3 rail_unconfirmed=0 resumed=1 suspended_after=1
```

Also absent: any `ACPM-MFD: refused ...`, `codec rail ... refused`,
`exynos-sysmmu 17e00000.sysmmu: disabled (bypass)`, any MAX98512 or
`hsi2c@108c0000` line, `C2 armed`, `C2 session` writes (the record stays
IDLE; `C2 quarantine marker ... clear` from the probe-time read is fine).

## 9. Failure signatures

| Signature | Meaning | State |
|---|---|---|
| no `exynos9810-codec-dcvdd` lines, `madera spi2.0` deferred | A2 gate not armed / refused (look for `audio A2 refused`) or the policy not sealed | codec in reset, LDO34 never written |
| `ACPM policy refuses LDO34` | DT flag missing | as above |
| `codec rails not in the 4.9 state` | L33 != 0xec or L34 vsel != 0x28 at probe | no regulator, codec in reset, no PMIC write |
| `codec rail val 0xc0 refused: ...` | precondition failed at the request (reason in the line) | no write; madera probe fails, reset low |
| `codec rail val 0xc0: read-back ...` / `acpm_ipc_send_data fail` on an "on", then `codec rail on failed (<err>): off recovery confirmed` | the on was sent but not confirmed; the off sequence put LDO34 back to 0x28 | enable fails; madera probe fails (reset low) or the resume fails; rail off, nothing latched; the self-test reports `codec-not-bound` or `resume` |
| `codec rail on failed ...: off recovery FAILED` or `codec rail: LDO34 off NOT confirmed (...)`, then `audio selftest A3: audio A3: codec DCVDD (LDO34) off not confirmed: ... ending this boot via the watchdog` | off could not be established (IPC/read failures in all 3 rounds, or 0x6b no longer vsel 0x28 / mode 00/11) | rail latched unconfirmed, every further LDO34 on refused; on a failed disable madera stays runtime-active (`Failed to disable DCVDD: <err>, staying active`); CL0 watchdog final stop -> SoC reset ~30 s later (else diagnostic emergency restart, else orderly reboot). Report the pstore tail and the logged 0x6b values |
| `codec rail: LDO34 off confirmed (...) in round 2/3` | a transient IPC/read failure during an off | rail off, nothing latched; worth reporting |
| `fails: rail-unconfirmed` | the self-test saw the latch (only if the watchdog has not reset the SoC yet) | as above |
| `codec rail: LDO34 on waits N us (off-to-on 20000 us)` | an "on" came within 20 ms of a confirmed off (e.g. a retry right after a recovery off) | informational: the on is delayed, not refused |
| `shutdown: codec DCVDD (LDO34) off NOT confirmed (<err>)` | off sequence failed at shutdown (PMIC reads or updates failing in all 3 rounds) | reboot continues; LDO34 may stay on until SBoot sets the rails; report the transport lines before it |
| `shutdown: codec DCVDD (LDO34) off confirmed` | normal (no write if it was already off) | |
| `madera spi2.0: Polling BOOT_DONE_STS timed out` / `Device failed initial boot` | no SPI answer: USI/SPI mode, pins, CS, clock rate, feedback delay, DCVDD not really up, reset polarity | reset low, LDO34 off (err path) |
| `madera spi2.0: Unknown device ID: <x>` / `Failed to read ID register` | SPI reads garbage or fail (rate/CS/feedback) | as above, no codec write |
| `spi ... clk_set_rate` errors / `13ac...` style clock errors for 10470000.spi | USI01 VCLK cannot give 100 MHz | transfers fail -> as above |
| `USIv2 configuration readback failed` on 104700c0.usi | SW_CONF or USI_CON did not take | no SPI controller, codec never probed |
| `audio selftest A3: FAIL ... fails: codec-not-bound` | madera probe failed or deferred (see above) | |
| `fails: codec-not-off-before` | codec not runtime-suspended at 115 s, or LDO34 on | report the `before:` line |
| `fails: resume` | third LDO34 "on" refused, or resume error | codec stays suspended |
| `fails: id` / `rev-changed` / `boot-done` | SPI reads wrong after the resume | |
| `fails: enable-bits-set <names>` | a codec enable bit reads set: something enabled a path | report; the codec suspends (DCVDD off) right after |
| `fails: dcvdd-not-off-after` | the codec did not suspend within 2 s or LDO34 stayed on | shutdown turns LDO34 off |
| `fails: ldo34-on-count` | the self-test did not add exactly one "on" request to the count it logged before it (an extra resume or a missing one) | |
| madera IRQ storm | impossible in A3: no host IRQ requested | |

## 10. Recovery

As every ROM-RAM trial (`audio-a2.md` section 10): the ramdisk reboots at
600 s; the A2 gate's deadline stops watchdog petting at 700 s; a panic
ends in a reset; if the phone does not come back, owner force restart
(Power + Vol Down ~7-10 s), the shim bounces to Lineage, restore bright
RECOVERY `8763860c`. An LDO34 off that cannot be confirmed ends the boot
by itself (section 4.1: watchdog final stop, so expect a reset ~30 s after
the `off not confirmed` line, then the shim bounce to Lineage). A3 leaves
no persistent state: LDO34 is volatile
PMIC state (SBoot sets the rails at the next boot; 4.9 madera owns LDO34
again), the codec loses everything without DCVDD/reset, and nothing is
written to storage. C2 is not armed, so the C2 record stays as the last
int7 boot left it (IDLE): the next int7 boot arms big C2 as before.

## 11. Running it

The usual ROM-RAM procedure (as A2, `audio-a2.md` section 7): flash the
pack to RECOVERY, `adb reboot recovery`, serial `CROWNLTE-UFS-READY-1`,
`CROWNLTE-UFS-PROBE-1`, `CROWNLTE-ROMRAM-START-1`; Lineage boots from RAM;
A2 at 60 s, A3 at 115 s; DONE/reboot at 600 s; then pmsg tail, restore
RECOVERY `8763860c`. No physical help needed, nothing audible, no headset.
Optional while adb is up: `cat /sys/devices/platform/audio-a3/a3_result`,
`cat /sys/devices/platform/soc@0/17c50000.abox/a2_result`,
`cat /sys/kernel/debug/regulator/regulator_summary`.

## 12. Build and artifacts

Build: `make O=/mnt/ssd/a3/out ARCH=arm64 LLVM=-18 -j3 Image` with
`crownlte-audio-a3.config`. 73 warnings, all in `bcmdhd_101_16` (int7: 73,
same kinds). W=1 clean (0 warnings) for every new or changed file:
`exynos9810-audio-a3.c`, `acpm_mfd.c`, `s2mps18-acpm.c`, `i2c-exynos5.c`
(merge resolution), `spi-s3c64xx.c`, `exynos-usi.c`, `exynos9810-abox-a2.c`,
`exynos-iommu.c`. A second `make Image` on the committed tree rebuilt
nothing. DTB: `KSRC=/mnt/ssd/a3/src KO=/mnt/ssd/a3/out
rom-ram/src/build-dtb.sh <dts> <dtb>`; the same command on this tree
rebuilds the int7 DTB 55c7e4ef byte for byte.

**Current: fix round 2 (r2).**

| Item | sha256 |
|---|---|
| `/mnt/ssd/a3/ko-audio-a3-r2/arch/arm64/boot/Image` (15c7fa188) | ee6d194cb3687c9ddc6c96687d8d433ffba48a4bc9b9f1a3805a0d74f5794dda |
| `exynos9810-crownlte-romram-v23a-int7-audio-a3.dtb` (unchanged) | 2cde5160f13a18ac6eba0265d47a535da24d21c0556a20c106fd0b9205056d00 |
| `arch/arm64/configs/crownlte-audio-a3.config` (= `.config`, unchanged) | 7a22a60cf7574093cb9c04ed1489515f526c328a5d05dc0e6a7a947ec20ac1e4 |
| `rom-ram/pack-romram-audio-a3-r2/recovery.img` (68149248 bytes) | 63a9949b5bc1784733cea31d5c43e83b0c051b907df543db36c665b4ba6017eb |

Superseded, do not run: r0 Image 82c22e42 (ab4a040c3), pack
`rom-ram/pack-romram-audio-a3` recovery b19faa28; r1 Image f315b1ec
(ca71159a4), pack `rom-ram/pack-romram-audio-a3-r1` recovery d1047720
(PC copies of both recovery.img deleted).

Pack: `rom-ram/src/pack-rom-ram.py rom-ram/pack-romram-audio-a3-r2 2cde5160...`
with `KO=/mnt/ssd/a3/ko-audio-a3-r2`,
`DTB_NAME=exynos9810-crownlte-romram-v23a-int7-audio-a3.dtb`,
`SHIM=bbea9590b`, `RAMDISK=rom-ram/build-32/diagnostic-initramfs.cpio.gz`
(82771399), loader 737db964, parent RECOVERY a8198be0, restore RECOVERY
8763860c: the env of `pack-romram-int7` and `pack-romram-audio-a2c-r2`
(script `/mnt/ssd/a3/scripts/pack-a3-r2.sh`; r2 loader 0d05551f). The image holds the device MAC
addresses (ramdisk EFS_RO_DIR): mode 0600, never publish. No ABOX
firmware inside (read from `/vendor/firmware` at run time). PC copy:
`C:\Users\Patrick\tools\trial-romram-20261104\audio-a3-r2\` (recovery.img,
manifest.json, PROVENANCE.txt). Fix round 1 and 2 builds: incremental, 0
new warnings; W=1 clean for `acpm_mfd.c`, `madera-core.c`,
`exynos9810-audio-a3.c`, `s2mps18-acpm.c`; config unchanged
(`olddefconfig` output identical); a second `make Image` rebuilt nothing.

## 13. Risks

- R1: first SPI on this 6.12 tree (`CONFIG_SPI` was off). New: USI01 SPI
  mode, spi-s3c64xx on 9810 with the Exynos850 port config, GPIO chip
  select. Failure modes are probe failures (codec in reset, LDO34 off),
  not hardware harm. The USI01 VCLK rate (100 MHz requested) is unproven
  (same open point as sensors S1 R2).
- R2: first PMIC regulator write for the codec. Bounded by the policy:
  bits 7:6 of 0x6b only, vsel 0x28 checked before, value read back after,
  LDO33 on required, 4 "on" per boot (r4). The 4.9 value 0xc0 (mode 11) is
  derived from the 4.9 driver (opmode default = enable mask, no initial
  mode in the DT), not read from a running 4.9 (on 4.9 the rail is off
  most of the time, runtime-suspended madera).
- R3: `CONFIG_REGULATOR=y` changes the regulator API from stubs to the
  core for every built-in driver (section 6). With no supplies in the DT
  they get the dummy regulator (always on, no hardware); behaviour should
  match the stubs, but it is a tree-wide config change on top of a
  hardware-tested baseline.
- R4: codec state while runtime-suspended is DCVDD off with reset high and
  AVDD/DBVDD on (mainline and 4.9 do the same). The 20 ms off time of 4.9
  is kept.
- R5: the A3 vehicle has no C2 (as the sensors S1 vehicle): big-core
  power is int6-like (WFI) during the trial. Nothing in A3 touches the C2
  record.
- R6: madera-irq fails to bind (no IRQ in DT) and pinctrl-madera binds
  with no mappings: expected, logged once. A later stage that adds the
  codec IRQ must decide the trigger (4.9 cell 0 vs madera level-low).
- R7: the 4-on limit allows one extra codec runtime resume (the spare
  fourth on); a fifth on (e.g. root writing `power/control` of spi2.0 more
  than once) is refused, the codec stays suspended with DCVDD off, and the
  self-test reports `resume`. An unexpected extra resume during the self-test
  window shows as `ldo34-on-count` (the delta from the logged `on_before` is
  not exactly one); one that happens before the self-test's snapshot is not
  detected by the delta check, only visible in the transport log lines.
- R8: everything in `audio-a2.md`/`-a2b.md`/`-a2c.md` risks applies to the
  A2 part unchanged; A2 and A3 never touch the same hardware (pd-aud vs
  PERIC0/PMIC/codec).
- R9 (fix round 1): if a DCVDD disable in a madera error path (probe
  `err_reset`, resume `err`) cannot be confirmed, madera ignores the error
  and the probe path's `regulator_put()` warns (`WARN_ON(enable_count)`).
  That WARN can only follow an `off NOT confirmed` line, after which the
  trial is already ending through the watchdog final stop.

## 14. Fix log

### Fix round 1 (Sol R1 on 85356ab11: CHANGES)

Line numbers as of ca71159a4.

| # | Finding | Fix | Commit |
|---|---|---|---|
| 1 | HIGH `acpm_mfd.c`:586: a failed enable verification can leave LDO34 on. If the firmware applies 0xc0 but the reply or read-back fails, the error returns without undoing the enable; madera's probe skips the DCVDD disable on `regulator_enable()` failure (`err_enable`) and runtime resume returns at once, so the regulator records no enable while the hardware may be powered | `acpm_mfd.c` `acpm_mfd_codec_rail_off()` (:549): bounded (3 rounds), verified off through the exact-register policy (vsel/mode precheck, value 0x00 only, read-back 0x28; never counted against the 2-on limit). `exynos_acpm_update_reg()` runs it after any "on" that was sent but not confirmed (:657), and for every off request (:643). An unconfirmed off latches the rail for the boot: further "on" refused (:647), `exynos_acpm_mfd_codec_rail_unsafe()` (:459). `exynos9810-audio-a3.c` `a3_dcvdd_failed()` (:124) after a failed enable/disable: off confirmed -> just fail; unconfirmed -> `a3_fail_trial()` (:107): CL0 watchdog final stop, else diagnostic emergency restart from a work item (:98), else orderly reboot | e09f92bf6, ca71159a4 |
| 2 | MEDIUM `exynos9810-audio-a3.c`:89 with `madera-core.c`:362: autosuspend reports success despite a disable failure; the self-test only notices later | `madera-core.c` `madera_runtime_suspend()` (:351): the `regulator_disable()` result is returned (:368); on failure the regmaps go live again and the caches are not dirtied, so the device stays runtime-active with the error recorded and the regulator keeps its enable count. The disable itself is the bounded verified off of item 1, and an unconfirmed off ends the trial (`a3_dcvdd_disable()` :144 -> `a3_fail_trial()`). The self-test also fails with `rail-unconfirmed` | 47a2587ee, e09f92bf6, ca71159a4 |

Pack r1: `rom-ram/pack-romram-audio-a3-r1` recovery d1047720 (Image
f315b1ec, DTB 2cde5160 and config 7a22a60c unchanged).

### Fix round 2 (Sol R2 on 911c73489: CHANGES; round 1 confirmed)

Line numbers as of 15c7fa188.

| # | Finding | Fix | Commit |
|---|---|---|---|
| 1 | MEDIUM `acpm_mfd.c`:657: the successful recovery off inside a failed enable bypasses `_regulator_do_disable()`, so `rdev->last_off` is not updated; a following enable (still allowed after "on" #1) could switch LDO34 on again within the required 20 ms | the transport keeps the interval itself: `acpm_mfd_codec_last_off` is set on every confirmed off in `acpm_mfd_codec_rail_off()` (:592, covers off requests, the recovery off and "already off"), and every "on" calls `acpm_mfd_codec_off_on_wait()` (:461) under the codec-rail mutex before its precheck (:670), sleeping out the rest of `ACPM_MFD_CODEC_OFF_ON_US` = 20000 us (`acpm_mfd.h`). The core's `off_on_delay` remains as a second guard | 1106b87c1 |
| 2 | MEDIUM `exynos9810-audio-a3.c`:251-253: shutdown returned silently when its first PMIC read failed, skipping all three off rounds and the unconfirmed-off report | `a3_dcvdd_shutdown()` (:244) calls the transport's bounded, verified off directly (it reads first, sends nothing if 0x6b reads 0x28, retries read failures, latches and logs an unconfirmed off) and logs `off confirmed` / `off NOT confirmed (<err>)` | 15c7fa188 |

Pack r2: `rom-ram/pack-romram-audio-a3-r2` recovery 63a9949b (Image
ee6d194c, DTB 2cde5160 and config 7a22a60c unchanged).

### Fix round 3 (Sol R3 on e50467bd9: CHANGES; round 2 confirmed)

| # | Finding | Fix | Commit |
|---|---|---|---|
| 1 | MEDIUM `exynos9810-audio-a3.c`:255: the shutdown off was serialized but not terminal: the A3 self-test work (no shutdown cancellation) could resume the codec after "off confirmed" during a reboot near 115 s, and with the unsafe latch clear "on" #2 was still allowed | `exynos_acpm_mfd_codec_rail_close()` (new, `acpm_mfd.c`) sets `acpm_mfd_codec_closed` under the codec-rail mutex; every later "on" is refused (`-ESHUTDOWN`, "closed for shutdown"), an "on" in progress finishes first, offs stay allowed. `a3_dcvdd_shutdown()` closes the rail before its final verified off; the A3 driver gained a `.shutdown` that drains its self-test work (`cancel_delayed_work_sync`), so the order in which the two devices shut down does not matter. A refused "on" takes the existing failed-enable path, finds the rail confirmed off and only fails | (this commit) |

### Fix round 4 (hardware run of r3, 2026-11-14: A2 PASS; A3 FAIL fails: resume)

The r3 run proved the codec probe on hardware (LDO34 0x28 -> 0xe8, CS47L93 silicon
revision 1, verified off) but the madera probe used both allowed "on" requests
(0.717 s and 0.748 s), so the self-test resume was refused by the limit
(`on-request limit reached`, rail confirmed off) and A3 reported `fails: resume`.
Change: `ACPM_MFD_CODEC_MAX_ON` 2 -> 4 (`acpm_mfd.h`), and the self-test checks
that it added exactly one "on" (`on_count == on_before + 1`, `exynos9810-audio-a3.c`)
instead of comparing with the limit. Every "on" keeps its precheck, read-back,
20 ms off-to-on gap and verified off; offs never count.
