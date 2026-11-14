# crownlte 6.12: audio stage A4a, codec-only headset tone (owner gate G2)

Design: gekko `roadmap/audio-design.md` section 5 "A4" (A4a), 1.2, 4.1
"Codec", 4.3, 4.4 G2. Branch `crownlte-audio-a4` from `crownlte-audio-a3`
b8baaf18d (A3 PASS on hardware 2026-11-14, pack 271a2edb; A2 PASS in the
same boot). Build only; not run on the phone. Sol R1 on 341e8271c:
CHANGES (MEDIUM DRE/EDRE, LOW lock time), fixed in fix round 1 (section
14); fix round 1 not re-reviewed yet. The hardware run needs the owner
(headset). **Current pack: `rom-ram/pack-romram-audio-a4-r1`** (section 12).

Owner decision 2026-11-14 ("Yes to all"): **G2 approved**: the first
audible output is a codec tone into a **headset held away from the ears**,
at a fixed low level. Kept from the decision: no amp write (both MAX98512
stay unbound and untouched), no speaker or earpiece path, nothing else
audible, `/efs` never written, no PMIC write except the approved LDO34
enable bits (G1, through the A3 policy).

A4a plays three 3 s, 1 kHz tones from the CS47L93 **Tone Generator 1**
into **HPOUT2L/R** (the 3.5 mm jack) at 150, 190 and 230 s boot time, each
announced 5 s before. No ABOX, no AIF, no DMA: the codec makes the tone
from its own SYSCLK. The A2 (60 s) and A3 (115 s) self-tests stay in the
vehicle as regression checks, and A4a refuses to start unless A3 passed in
the same boot.

## 1. What A4a adds

| Commit | Content |
|---|---|
| 5794aaec4 | `exynos9810-audio-a3.c` + new `include/soc/samsung/exynos9810-audio-a3.h`: A3 exports its enable-register table, `exynos9810_audio_a3_passed()`, `exynos9810_audio_a3_codec_force_off()`, `exynos9810_audio_a3_end_trial()` (A3 behaviour unchanged) |
| 4fcfe802d | `acpm_mfd.h`: LDO34 "on" limit 4 -> 7 (section 4) |
| ca144e2ee | `drivers/soc/samsung/exynos9810-audio-a4a.c`, Kconfig `EXYNOS9810_AUDIO_A4A`, Makefile |
| f12acd7a8 | `exynos9810-crownlte-romram-audio-a4.dtsi`, `exynos9810-crownlte-romram-v23a-int7-audio-a4.dts` |
| 33fdb9df0 | `arch/arm64/configs/crownlte-audio-a4.config` (= A3 config + `CONFIG_EXYNOS9810_AUDIO_A4A=y`) |
| e1e3fc0d3, 341e8271c | this file |
| f811619b4 | fix round 1: `registers.h`, `cs47l92-tables.c`: DRE_ENABLE 0x440 / EDRE_ENABLE 0x448 readable, defaults and bits as 4.9 (section 3.4) |
| 15a8a3b9f | fix round 1: A4a clears the HPOUT2 DRE/EDRE bits for the tone, write allow-list, lock time |
| (the commit adding this table row) | fix round 1: this file |

Mainline code changed in one place (fix round 1, f811619b4): the CS47L92
regmap tables and register header get back the DRE_ENABLE / EDRE_ENABLE
registers that the 4.9 Cirrus tables list (readable, default 0x003f);
madera core, regulator, SPI and ASoC code are untouched.

### 1.1 Why direct codec register writes, not the madera ASoC codec

The ASoC codec driver (`cs47l92.c`) only powers paths through DAPM inside
a sound card. A4a has no card (no ABOX DAI links, amps unbound), and
bringing up a card would add the machine driver, ABOX DAIs and a dozen
DAPM side paths at once. A4a instead performs exactly the register
sequence that DAPM/`madera.c` would perform for "Tone Generator 1 ->
HPOUT2", as a fixed list in one file: every value is a constant derived
below from the mainline/4.9 driver code, every write is read back, and
the teardown restores every register that was written. The writes go
through the madera regmap with the register cache **bypassed**, so the
cache keeps the pre-test values: the next codec power cycle (LDO34 off,
reset) can only bring back the A3 state.

## 2. Clock source: MCLK1 = AP CLKOUT0 (as 4.9)

4.9 chain (all read in `/root/crownlte-hid-kernel`):

- DT `sound` node (`exynos9810-crownlte_eur_open_26.dts`:12697):
  `clock-names = "xclkout"; clocks = <26 921>;` and
  `cirrus,fll1-refclk = <1 0 26000000>` (FLL1, source 0 = MCLK1, 26 MHz),
  `cirrus,sysclk = <1 4 98304000>` (SYSCLK, source 4 = FLL1).
- 921 = `OSC_AUD` = `CLK_CLKOUT_BASE + 1` (`include/dt-bindings/clock/exynos9810.h`:331-333);
  `clk-exynos9810.c`:475 `VCLK(OSC_AUD, VCLK_CLKOUT0, ...)`.
- `star_madera.c`:483 `clk_enable(xclkout)` at `SND_SOC_BIAS_STANDBY`
  (before setting SYSCLK and FLL1), `clk_disable(xclkout)` at
  `SND_SOC_BIAS_OFF` (:507).
- `cal-if/ra.c` `ra_enable_clkout()`: `exynos_pmu_update(0xa00, sel field,
  sel)` then `exynos_pmu_update(0xa00, bit 0, 0)`; disable sets bit 0.
  `cal-if/exynos9810/clkout_exynos9810.c`: CLKOUT0 offset 0xa00, select
  bits 13:8 (width 6), select value 0x1 = TCXO, enable bit 0 (1 =
  disabled). PMU base 0x14060000, so **PMU 0x14060a00**.
- No pin setup: the 4.9 DT pin groups `aud-codec-mclk`/`-idle` (gpb0-0
  func 2, inside pd-aud) have **no user** (no phandle reference), so the
  codec MCLK1 comes from the dedicated CLKOUT0 pad, not gpb0-0.
- 6.12 has the same path (`clk-exynos9810-legacy.c`:475, `ra.c`
  `ra_enable_clkout()` through the PMU syscon), unused so far.

Safety for the rest of the SoC: in 4.9 only the codec uses CLKOUT0
(`<26 921>` appears once in the DT); NFC uses CLKOUT1 (`<26 920>`, PMU
0xa0c), which A4a never touches. The 6.12 PMU sleep sequences touch the
CMU `CLKOUT_CON_*` registers, not PMU 0xa00. A4a writes only the select
field and the disable bit, with the same masks as 4.9, and refuses
(`clkout0-in-use`, no write) if it finds CLKOUT0 already **enabled with a
different source**. After every tone it puts both fields back to the
value it found (normally "disabled", the 4.9 `clk_disable()` state) and
reads it back. The clock only reaches the codec MCLK1 pin (1.8 V DBVDD
domain, LDO33 always on).

## 3. Codec register sequence

Values from mainline `sound/soc/codecs/madera.c`, `cs47l92.c`,
`drivers/mfd/cs47l92-tables.c`, `include/linux/mfd/madera/registers.h`;
the FLLHJ code is identical in 4.9 `sound/soc/codecs/madera.c`.

### 3.1 FLL1 26 MHz -> SYSCLK 98.304 MHz (`madera_fllhj_apply()`)

`madera_fllhj_set_refclk()` halves the requested SYSCLK: fout 49.152 MHz.

| Step (madera_fllhj_apply) | Value |
|---|---|
| refdiv: first n with 26 MHz / 2^n <= 13 MHz (`MADERA_FLLHJ_MAX_THRESH`) | 1, fref 13 MHz |
| fref >= `MID_THRESH` 1.152 MHz | lockdet_thr 8, gains `HIGH_GAINS` 0x21f0, fbdiv 1 |
| 49.152 MHz % 13 MHz != 0: fractional | fast_clk 3 (VCO = 6 x fout = 294.912 MHz), hp 3, N 4..255 |
| gcd(294912000, 13 x 10^6) = 8000 | num 36864, lambda 1625 |
| N = 36864 / 1625, theta = 36864 % 1625 | **N 22, theta 1114 (0x45a), lambda 1625 (0x659)** |

Check: 13 MHz x (22 + 1114/1625) = 294.912 MHz, / 6 = 49.152 MHz, x 2 =
**98.304 MHz** (asserted at compile time; the driver recomputes it from the
read-back FLL registers and refuses to enable SYSCLK unless it is exactly
98304000 Hz).

### 3.2 Every codec write of one tone, in order

FLL1 base 0x170. "check" = bits compared on read-back.

| # | Register | Field written | Value | check | Source of the step |
|---|---|---|---|---|---|
| 1 | 0x102 SAMPLE_RATE_1 | bits 4:0 | 0x03 (48 kHz; POR 0x11 = 8 kHz) | 0x1f | tone/mixer/OUT2 rate; `madera_sr_vals[3]` |
| 2 | 0x171 FLL1_CTRL_1 | HOLD (bit 2) | 1 | bit 2 | `madera_fllhj_enable()` |
| 3 | 0x172 FLL1_CTRL_2 | whole register | 0x0016 (N 22, CTRL_UPD 0) | 0x03ff | `madera_fllhj_apply()` |
| 4 | 0x173 FLL1_CTRL_3 | THETA | 0x045a | 0xffff | |
| 5 | 0x174 FLL1_CTRL_4 | LAMBDA | 0x0659 | 0xffff | |
| 6 | 0x175 FLL1_CTRL_5 | FB_DIV | 0x0001 | 0x03ff | |
| 7 | 0x176 FLL1_CTRL_6 | REFCLK_DIV (7:6) | 1 | 0x00c0 | |
| 8 | 0x178 FLL1 gain | whole | 0x21f0 | 0xffff | |
| 9 | 0x17a FLL1_CTRL_10 | HP (15:14), PHASEDET_ENA (12) | 3, 1 | 0xd000 | |
| 10 | 0x17b FLL1_CTRL_11 | LOCKDET_THR (4:1) | 8 | 0x001e | |
| 11 | 0x17d FLL1 digital test 1 | SYNC_EFS_ENA (8), CLK_VCO_FAST_SRC (1:0) | 0, 3 | 0x0103 | |
| 12 | 0x171 | REFCLK_SRC (15:12) | 0 = MCLK1 | 0xf000 | `madera_fllhj_enable()` |
| 13 | 0x171 | ENA (bit 0) | 1 | bit 0 | |
| 14 | 0x17b | LOCKDET (bit 0) | 1 | bit 0 | |
| 15 | 0x172 | CTRL_UPD (bit 15) | 1 | 0x03ff (N only: CTRL_UPD read-back not relied on) | |
| 16 | 0x171 | HOLD | 0 | bit 2 | then poll IRQ1_RAW_STATUS_2 (0x1881) FLL1_LOCK_STS1 (bit 8), <= 300 ms |
| 17 | 0x101 SYSTEM_CLOCK_1 | FRAC, FREQ, SRC | 0x0404 (98.304 MHz from FLL1; = POR) | 0x870f | `madera_set_sysclk()` |
| 18 | 0x101 | SYSCLK_ENA (bit 6) | 1 | bit 6 | "SYSCLK" supply; then `madera_spin_sysclk()` (4 reads, 300 us); IRQ1_RAW_STATUS_1 SYSCLK_FAIL must be 0 |
| 19 | 0x020 TONE_GENERATOR_1 | TONE1_ENA (bit 0) | 1 | bit 0 | "Tone Generator 1" PGA |
| 20 | 0x440 DRE_ENABLE | DRE2L_ENA (2), DRE2R_ENA (3) | 0, 0 | 0x000c | HPOUT2 DRE off, outputs still off (section 3.4) |
| 21 | 0x448 EDRE_ENABLE | EDRE_OUT2R_THR1_ENA (2), EDRE_OUT2L_THR1_ENA (3) | 0, 0 | 0x000c | HPOUT2 EDRE off (section 3.4) |
| 22 | 0x419 DAC_DIGITAL_VOLUME_2L | MUTE (8), VOL (7:0) | muted, **0x30** | 0x01ff | volume first, muted |
| 23 | 0x41d DAC_DIGITAL_VOLUME_2R | VU (9), MUTE, VOL | VU, muted, **0x30** | 0x01ff | VU latches L and R |
| 24 | 0x690 OUT2LMIX_INPUT_1_SOURCE | source (7:0) | 0x04 = Tone Generator 1 | 0x00ff | `madera_mixer_values[1]` |
| 25 | 0x698 OUT2RMIX_INPUT_1_SOURCE | source | 0x04 | 0x00ff | |
| - | (0x419/0x41d read back: VOL <= 0x30 or no output) | | | | cap check on the hardware value |
| 26 | 0x400 OUTPUT_ENABLES_1 | OUT2L_ENA (3), OUT2R_ENA (2) | 1, 1 | whole register = 0x000c | `madera_hp_ev()` POST_PMU; then 12 ms (`madera_out_ev()` 6 ms per CS47L92/93 HP output) |
| - | (IRQ1_STATUS_12 0x180b and raw 0x188b: HP2L/R_SC bits 2/3 must be 0) | | | | short-circuit check, still muted |
| 27 | 0x419 | MUTE | 0 | 0x01ff | unmute ("HPOUT2 Digital Switch") |
| 28 | 0x41d | VU, MUTE | 1, 0 | 0x01ff | **tone audible from here**, 3000 ms |

Write guard (fix round 1): `a4a_update()` is the only codec write path
and refuses (`REFUSED write to R...: not an A4a register` /
`REFUSED R... changes bits ... outside ...`, `-EPERM`, nothing sent) any
register outside the 20 saved registers and any change of a bit outside
the allowed bits of that register: SAMPLE_RATE_1 0x001f; FLL1_CTRL_1
0xf005; FLL1_CTRL_2 0x83ff; FLL1_CTRL_3/4 0xffff; FLL1_CTRL_5 0x03ff;
FLL1_CTRL_6 0x00c0; FLL1 gain 0xffff; FLL1_CTRL_10 0xd000; FLL1_CTRL_11
0x001f; FLL1 digital test 1 0x0103; SYSCLK_1 0x874f; TONE_GEN_1 0x0001;
**DRE_ENABLE 0x000c; EDRE_ENABLE 0x000c**; DAC_VOL_2L 0x01ff; DAC_VOL_2R
0x03ff; OUT2L/RMIX_SRC1 0x00ff; OUTPUT_ENABLES_1 0x000c. The HPOUT2
volume cap check (section 4) applies on top.

Not written, but required before the first write (else `pre-state`, no
write at all): TONE1/2_ENA, SYSCLK_ENA, FLL1 ENA, OUTPUT_ENABLES_1 all 0;
OUT2L/R mixer input 1 source none, inputs 2-4 sources none (0x692/4/6,
0x69a/c/e); OUT2L/R mixer input 1 **volume 0x0080 = 0 dB** (0x691/0x699,
POR; the level budget below relies on it); HPOUT2 volumes muted or at/below
the cap; HP2 short-circuit flags clear (latched 0x180b and live 0x188b);
FLL1 not locked; and the 16 A3 enable registers (tone, SYSCLK, ASYNCCLK,
DSPCLK, OPCLK, FLL1/2, mic charge pump, mic biases, input/output/AIF1
enables) all clear.

Left at the A3 values (POR / CS47L92 patch): OUTPUT_RATE_1 (OUTCLK =
SYSCLK, rate 1), OUTPUT_PATH_CONFIG_2*, the OUT1/OUT3 DRE/EDRE bits
(0x440/0x448 bits 0-1 and 4-5, whatever they read; the OUT2 bits are
cleared for the tone, section 3.4), DRE control 0x442 (CS47L92 patch
0x0304), EDRE manual 0x44a (not in either regmap; 4.9 writes it only for
the CS47L35/85/WM1840 clamp), the HP2
short-circuit protection control 0x4a1 (0: the CS47L92 register patch,
applied by 4.9 and mainline, writes 0 to 0x4a0-0x4a2; A4a keeps the vendor
value and reads the SC flags anyway), HP clamp / HPDET registers (no
accessory detect in 6.12; 4.9 extcon only clamps OUT1 here, `out_clamp[0]`),
noise gate, EQ/DRC, every AIF register.

### 3.3 Teardown (always, once any codec write was attempted)

Every step runs even if an earlier one failed:

1. 0x419 MUTE 1; 0x41d VU + MUTE 1 (silent from here).
2. 0x400 OUT2L/R_ENA 0, 2 ms (`madera_out_ev()` 1 ms per output).
3. 0x690/0x698 source 0; 0x020 TONE1_ENA 0.
4. `madera_spin_sysclk()`, 0x101 SYSCLK_ENA 0.
5. `madera_fllhj_disable()`: 0x17b LOCKDET 0, 0x171 HOLD 1, 0x171 ENA 0,
   wait for FLL1_LOCK_STS1 = 0, 0x172 CTRL_UPD 0.
6. Every saved register (the 20 in 3.2, read before the first write) back
   to its saved value, last written first; the outputs are already off
   when DRE_ENABLE/EDRE_ENABLE get their saved OUT2 bits back.
7. Verify: each of the 20 reads its saved value, the 16 A3 enable
   registers read clear, FLL1 not locked. Logged `teardown verified` or
   `teardown NOT VERIFIED`.
8. CLKOUT0 back to the value found (disable bit first, then the select
   field), read back.
9. Regmap cache bypass off, `pm_runtime_put_autosuspend()`: madera
   suspends after 100 ms, DCVDD (LDO34) off through the A3 policy
   (verified off, 3 rounds); A4a waits up to 2 s and requires runtime
   suspended + 0x6b = 0x28.

### 3.4 HPOUT2 DRE / EDRE (fix round 1)

Evidence (4.9 Cirrus tree, `/root/crownlte-hid-kernel`):

| Item | 4.9 source |
|---|---|
| `{ 0x00000440, 0x003f }, /* DRE Enable */`, `{ 0x00000448, 0x003f }, /* EDRE Enable */` | `drivers/mfd/cs47l92-tables.c`:292-293 (reg defaults); readable :1336-1337 |
| 0x440: DRE3R_ENA 0x20, DRE3L_ENA 0x10, **DRE2R_ENA 0x08, DRE2L_ENA 0x04**, DRE1R_ENA 0x02, DRE1L_ENA 0x01 | `include/linux/mfd/madera/registers.h`:4704-4728 |
| 0x448: EDRE_OUT4L/R_THR1..3 (bits 6-11, no OUT4 on CS47L92), EDRE_OUT3L_THR1 0x20, OUT3R 0x10, **EDRE_OUT2L_THR1_ENA 0x08, EDRE_OUT2R_THR1_ENA 0x04**, OUT1L 0x02, OUT1R 0x01 | `registers.h`:4730-4778 |
| "HPOUT2 DRE Switch" = 0x440 DRE2L/DRE2R shifts; "HPOUT2 EDRE Switch" = 0x448 EDRE_OUT2L/OUT2R_THR1 shifts | `sound/soc/codecs/cs47l92.c`:433-445 |
| Lineage default path: `HPOUT2 DRE Switch` = 1, `HPOUT2 EDRE Switch` = 1 (off only in some call/voice paths) | `vendor/etc/mixer_paths.xml`:148-149 |

Mainline `cs47l92-tables.c` had neither register (no default, not
readable: a regmap read returns -EIO) and mainline `cs47l92.c` has no DRE
control, so mainline never writes them: after a codec reset they hold the
hardware reset value, which the 4.9 table gives as 0x003f, i.e. DRE and
EDRE **on** for HPOUT1-3. Fix round 1 (f811619b4) adds both registers,
their bits and the 4.9 readable/default entries to mainline; A4a reads
them through the cache-bypassed regmap (the hardware value, not the
table default) and logs them before every tone:

```
audio selftest A4a: tone N before: DRE_ENABLE 0x440 = 0x.... (HPOUT2 DRE on|off|partly on), EDRE_ENABLE 0x448 = 0x.... (HPOUT2 EDRE ...); 4.9 default 0x003f
```

DRE (dynamic range enhancement) moves gain between the digital path and
the analogue output stage depending on the signal level; EDRE adds
threshold-driven steps. Whether either can ever make the total gain higher
than the digital setting is not documented in the driver code, so A4a
does not rely on it: writes 20/21 clear exactly the two HPOUT2 bits in
each register (mask 0x000c, nothing else may change: write guard), read
back, before the outputs are enabled; the analogue output stage then runs
at its fixed gain, and the -40 dB digital cap is the whole gain story.
After the outputs are off the saved values come back (restore) and are
verified. The OUT1/OUT3 bits are never changed.

## 4. Volume cap

The cap is `A4A_HP2_VOL_CAP` = **0x30** in `exynos9810-audio-a4a.c`, and
the level used is `A4A_HP2_VOL` = 0x30.

- Scale: `cs47l92.c` "HPOUT2 Digital Volume" = `SOC_DOUBLE_R_TLV(...,
  MADERA_DAC_DIGITAL_VOLUME_2L/2R, OUT2L_VOL_SHIFT, 0xbf, 0,
  madera_digital_tlv)` and `madera.c`:1614 `madera_digital_tlv =
  DECLARE_TLV_DB_SCALE(-6400, 50, 0)`: dB = -64 + 0.5 x code. 0x80 =
  0 dB, 0xbf = +31.5 dB, **0x30 = -40.0 dB**. POR 0x0180 = 0 dB muted.
- Reference: Lineage's `mixer_paths.xml` never sets "HPOUT2 Digital
  Volume" (only "HPOUT2 Digital Switch" = 1) and sets the mixer input
  volume to 32 (= 0 dB), so the normal headset path runs the codec output
  stage at 0 dB with Android's volume applied upstream. A4a runs the
  output stage **40 dB below that**.
- Signal: Tone Generator 1 (no DC override, POR level) is taken as a full
  scale (0 dBFS) worst case; mixer input 1 = 0 dB (checked, not written);
  no other mixer input; **HPOUT2 DRE and EDRE off** for the tone (section
  3.4), so the analogue output stage has its fixed gain and no
  level-dependent gain change. Output = 0 dBFS - 40 dB. With a typical madera
  headphone full scale of about 1 Vrms (datasheet class value, not
  measured on this board) that is about **10 mVrms**, i.e. about 3 uW into
  a 32 ohm earpiece: roughly 75-85 dB SPL for a 100-110 dB/mW earbud
  **if it were in the ear** (3 s, well below the 85 dB(A) 8-hour limit),
  and far lower with the headset held away from the ears, as agreed.
- Enforcement (the code cannot exceed it):
  - `static_assert(A4A_HP2_VOL <= A4A_HP2_VOL_CAP)` and
    `static_assert(A4A_HP2_CDB(A4A_HP2_VOL_CAP) <= -4000)`;
  - every codec write goes through `a4a_update()`, which refuses
    (`-EPERM`, `REFUSED ... above the -40 dB cap`) any value for 0x419 or
    0x41d that is unmuted with a volume code above the cap;
  - the outputs are enabled only after both registers read back at or
    below the cap from the hardware;
  - during the tone, every 100 ms poll re-reads both registers; a code
    above the cap ends the tone at once.
  - no other gain may rise: the mixer input volume is required to read
    0 dB, the tone level registers (0x21-0x24) are not written (not in the
    allow-list), and the only DRE/EDRE change the write guard permits is
    clearing/restoring the HPOUT2 bits (0x000c) of 0x440/0x448.

## 5. LDO34 budget

`ACPM_MFD_CODEC_MAX_ON` 4 -> **7** = madera probe 2 (seen on hardware) +
A3 self-test 1 + A4a **3** (one codec runtime resume per tone) + 1 spare.
Expected count after the last tone: 6. Every other guard of the A3 policy
is unchanged: vsel/mode precheck, LDO33 0xec before every on, read-back,
20 ms off-to-on gap in the transport, verified off (3 rounds), the
unconfirmed-off latch (later ons refused, trial ends via the watchdog),
the terminal shutdown close. Each A4a tone checks that the "on" count grew
by exactly one (`ldo34-on-count`). One resume per tone (instead of one
resume for all three) makes every tone end with the codec unpowered and
the off verified; between tones the codec is off, as after A3.

## 6. Timeline (boot time)

| Time | What |
|---|---|
| ~0.7 s | madera probe: LDO34 on #1, #2 (autosuspend after) |
| 60 s | A2 ABOX firmware boot test (regression), done ~95 s |
| 104-109 s | int7 self-tests |
| 115 s | A3 codec self-test: LDO34 on #3, must PASS |
| **145 s** | `audio selftest A4a: tone in 5 s (1/3 at ~150000 ms) ...` |
| **150 s** | tone 1: resume (LDO34 on #4), checks, CLKOUT0, FLL1 lock, **3 s tone**, teardown, LDO34 off; per-tone PASS/FAIL line ~154 s |
| **185 s** | `tone in 5 s (2/3 ...)` |
| **190 s** | tone 2 (LDO34 on #5) |
| **225 s** | `tone in 5 s (3/3 ...)` |
| **230 s** | tone 3 (LDO34 on #6); overall line ~234 s |
| 600 s | ramdisk PID1 deadline: reboot; 700 s: A2 watchdog deadline |

Each tone is about 3.0 s of sound starting about 0.05-0.4 s after the
planned time (resume ~20-30 ms, FLL1 lock <= 300 ms). The DT times are
validated at probe: first >= 130 s, >= 20 s apart, last <= 300 s.

Owner: plug the headset before 145 s, hold it **away from the ears**
near the laptop microphone; the camera laptop records from 140 s to 240 s.

## 7. Every hardware write in an A4a boot, and its guard

Besides everything int7, A2 and A3 write (unchanged: `audio-a3.md`
section 7):

| When | Write | Guard |
|---|---|---|
| each tone, resume | gpg1-0 low; **PMIC 0x6b 0x28 -> 0xe8 (LDO34 on #4/#5/#6)**; gpg1-0 high; BOOT_DONE ack; cache sync (patch + CLOCK_32K_1) | A2 guard (watchdog deadline) at every tone; A3 passed this boot; rail not latched unsafe; no earlier tone failed; codec runtime suspended and 0x6b = 0x28 before; the A3 policy (vsel/mode, LDO33 0xec, on-count < 7, read-back, 20 ms gap) |
| each tone, before the first codec write | none: ~70 SPI reads (ID, BOOT_DONE, 20 saved (incl. DRE_ENABLE, EDRE_ENABLE) + 11 precondition + 16 A3 registers; jack registers at tone 1) | any precondition failing -> `pre-state`/`spi-read`, no write, codec suspends |
| each tone | **PMU 0x14060a00 (CLKOUT0)**: select bits 13:8 = 0x1 (TCXO), then bit 0 = 0 | refused if found enabled with another source; read back = TCXO enabled, else no codec write; restored to the value found after the tone (read back) |
| each tone | **codec writes 1-28 of section 3.2** (incl. HPOUT2 DRE/EDRE bits off) | write guard: only the 20 saved registers, only their allowed bits (section 3.2); each read back under its mask (stop at the first mismatch -> teardown); FLL1 must lock within 300 ms; SYSCLK computed from the read-back FLL registers must be 98304000; SYSCLK_FAIL must stay 0; volume cap (section 4); HP2 SC flags clear before unmute |
| each tone, 3 s | none (30 polls) | each 100 ms: HP2 SC flags (latched + live), FLL1 lock, SYSCLK_FAIL, OUTPUT_ENABLES_1 == 0x000c only, volumes <= cap; any fault -> teardown at once, tone FAIL, no further tone |
| each tone, teardown | codec: mute, outputs off, mixers none, tone off, SYSCLK off, FLL1 off, then the 20 saved registers restored (HPOUT2 DRE/EDRE bits back to the found value, outputs already off) | read back; verified against the saved values + the 16 A3 enable registers + FLL1 unlock |
| each tone, end | **PMIC 0x6b 0xe8 -> 0x28 (LDO34 off)** via madera runtime suspend | A3 policy verified off; unconfirmed -> latch + watchdog end (A3 path) |
| only if the silence cannot be confirmed (teardown not verified **and** codec not suspended / 0x6b not 0x28) | **PMIC 0x6b off sequence** directly (`exynos9810_audio_a3_codec_force_off()`: rail closed for the boot, verified off), then the boot ends (CL0 watchdog final stop, else diagnostic emergency restart, else orderly reboot) | the A3 off routine: value 0x00 only, 3 rounds, read-back |

Never written: any other PMIC register, the MAX98512 amps (no driver,
HSI2C18 node disabled), HPOUT1/HPOUT3/SPKDAT/EPOUT enables (OUTPUT_ENABLES_1
is read back as exactly 0x000c), mixers of any other output, AIF/ABOX/UAIF
pins, gpb0-0 or any other pin, PMU CLKOUT1, the jack-detect and HPDET
registers, `/efs`, storage.

## 8. Expected lines (PASS)

Boot:

```
exynos9810-audio-a4a audio-a4a: PMU CLKOUT0 0xa00 at probe: 0x........ (read only)
exynos9810-audio-a4a audio-a4a: audio A4a headset tone armed: 3 x 3000 ms 1 kHz at ~150000/190000/230000 ms, HPOUT2 -40.0 dB (cap -40.0 dB), needs A3 PASS; codec /soc@0/usi@104700c0/spi@10470000/codec@0
```

A2 (60 s) and A3 (115 s) as `audio-a3.md` section 8, except the A3 line
now reads `ldo34_on=3` with the 7-on limit (no change in the line itself).

Each tone (tone 1 shown):

```
audio selftest A4a: tone in 5 s (1/3 at ~150000 ms): 1 kHz, HPOUT2L/R only, -40.0 dB digital, 3000 ms. Headset AWAY from the ears.
audio selftest A4a: tone 1/3 start at 150xxx ms (planned 150000 ms)
exynos9810-audio-a4a audio-a4a: audio A2 guard: ... allowed at ...
ACPM-MFD: codec rail update reg=0x6b val=0xc0 ... 0x6b 0x28 -> 0xe8 ...: 0
audio selftest A4a: tone 1: codec resumed: id 0x6371 IRQ1_RAW_STATUS_1 0x.... (BOOT_DONE set), LDO34 on requests 4
audio selftest A4a: jack (read only): JACK_DETECT_ANALOGUE 0x0000: detection circuit off (no accessory detect driver in 6.12), state unknown; ...
audio selftest A4a: tone 1 before: R0x0102 SAMPLE_RATE_1 = 0x0011        (20 lines)
audio selftest A4a: tone 1 before: DRE_ENABLE 0x440 = 0x003f (HPOUT2 DRE on), EDRE_ENABLE 0x448 = 0x003f (HPOUT2 EDRE on); 4.9 default 0x003f   (expected values, not yet seen on hardware)
audio selftest A4a: tone 1 before: 16 A3 enable registers read, 0 with enable bits set
audio selftest A4a: tone 1: PMU CLKOUT0 0xa00 = 0x........ (sel N, disabled)
audio selftest A4a: tone 1: PMU CLKOUT0 0x........ -> 0x00000100 (TCXO 26 MHz to codec MCLK1)   (other bits as found)
audio selftest A4a: tone 1: R0x0102 0x0011 -> 0x0003 (read back 0x0003)      (one line per write, 26 writes)
audio selftest A4a: tone 1: FLL1 locked after N us
audio selftest A4a: tone 1: SYSCLK from FLL1 = 98304000 Hz (MCLK1 26 MHz assumed)
audio selftest A4a: tone 1: SYSCLK on, IRQ1_RAW_STATUS_1 0x.... (SYSCLK_FAIL clear)
audio selftest A4a: tone 1: HPOUT2 enabled (muted): IRQ1_STATUS_12 0x0000 RAW_12 0x0000 RAW_OUTPUT_STATUS_1 0x....
audio selftest A4a: tone 1: 1 kHz tone ON (HPOUT2L/R -40.0 dB) at 150xxx ms
audio selftest A4a: tone 1: tone done after 30xx ms (30 polls, last IRQ1_STATUS_12 0x0000 RAW_12 0x0000)
audio selftest A4a: tone 1: R0x0419 ... (teardown and restore writes, ~30 lines)
audio selftest A4a: tone 1 after: 16 A3 enable registers read, 0 with enable bits set
audio selftest A4a: tone 1: teardown verified: every written register restored, all enables clear (NN codec writes this tone)
audio selftest A4a: tone 1: PMU CLKOUT0 restored to 0x........ (found 0x........): ok
ACPM-MFD: codec rail update reg=0x6b val=0x00 ... 0x6b 0xe8 -> 0x28 ...: 0
audio selftest A4a: tone 1/3 PASS fll1=locked sysclk=98304000 hpout2=on tone_ms=30xx vol=-40.0dB writes=NN l34=0x28/0x28 ldo34_on=4 clkout0=restored
```

After tone 3 (~234 s):

```
audio selftest A4a: PASS fll1=locked sysclk=98304000 hpout2=on tones=3x3000ms vol=-40.0dB ldo34_on=6 writes=NNN lock_us_max=NNN
```

plus the owner hears three short beeps and the laptop recording shows
three ~3 s, 1 kHz bursts at about 150, 190 and 230 s. Result also in
`/sys/devices/platform/audio-a4a/a4a_result` while adb is up.

Absent: any `REFUSED`, `NOT VERIFIED`, `NOT CONFIRMED`, `SHORT CIRCUIT`,
`clock fault`, `codec silence not confirmed`, any MAX98512 /
`hsi2c@108c0000` line, any `ACPM-MFD: refused`.

## 9. Failure signatures

| Signature | Meaning | State |
|---|---|---|
| `refused: the audio A3 self-test did not pass in this boot` + `FAIL tones_passed=0/3 ... stopped: a3-not-passed` | A3 failed or was late | nothing written by A4a |
| `fails: guard` / `rail-unsafe` / `codec-not-bound` / `codec-not-off-before` | A2 gate, rail latch, madera or codec state not as after A3 | no write |
| `fails: resume` | LDO34 on refused (limit/latch/shutdown) or madera resume error | codec suspended |
| `fails: id-or-boot-done` / `spi-read` | SPI reads wrong after the resume | no codec write; codec suspends |
| `precondition ... failed` / `codec not in the idle state`, `fails: pre-state` | a register differs from the A3 idle state (look at the `before:` lines) | no codec write |
| `fails: clkout0-in-use` | CLKOUT0 found enabled with another source | nothing written |
| `fails: clkout0` | PMU read/write error or CLKOUT0 did not read back as TCXO enabled | codec untouched; CLKOUT0 restored |
| `FLL1 did not lock within 300 ms (no MCLK1?)`, `fails: fll1-no-lock` | **no MCLK**: CLKOUT0 not reaching the codec (wrong register, pad, or the TCXO select), or FLL settings | teardown (FLL off, restore), CLKOUT0 restored, codec off. Report the CLKOUT0 lines. Nothing was audible |
| `SYSCLK from FLL1 = <n> Hz`, `fails: start` (n != 98304000) | read-back FLL registers differ | as above |
| `SYSCLK on ... (SYSCLK_FAIL SET)`, `fails: start` | SYSCLK not running | as above |
| `read back 0x...., expected ...`, `fails: start` | a codec write did not take | as above |
| `HPOUT2 enabled (muted): ...` with SC bits, `fails: start` | short-circuit flag before unmute: plug/jack fault | as above, nothing audible |
| `HPOUT2 SHORT CIRCUIT flag`, `fails: fault-during-tone` | short during the tone | tone ends at once, teardown |
| `clock fault: ...`, `fails: clock-fault` | FLL1 lost lock or SYSCLK_FAIL during the tone | tone ends at once |
| `output state changed`, `fails: fault-during-tone` | outputs/volume changed under A4a (nothing else should write the codec) | tone ends at once |
| `REFUSED R0x0419/0x041d ... above the -40 dB cap`, `fails: volume-cap` | a write would have exceeded the cap (code bug) | write not sent; teardown |
| `REFUSED write to R...: not an A4a register` / `REFUSED R... changes bits ... outside ...`, `fails: start` (or `teardown-not-verified`) | a write outside the allow-list (code bug), or a saved register holds unexpected bits that a restore would change | write not sent; teardown continues; codec powers off |
| `before: DRE_ENABLE ... partly on`, or values other than 0x003f | DRE/EDRE reset value differs from the 4.9 table | informational: A4a clears the OUT2 bits whatever they are and restores them |
| `read R0x0440 failed` / `R0x0448`, `fails: spi-read` | the regmap refuses the read (tables fix missing) | no codec write |
| `teardown NOT VERIFIED`, `fails: teardown-not-verified` | a restore/verify read or write failed | codec powers off right after (LDO34 off): silence by power |
| `fails: dcvdd-not-off-after` | codec not suspended within 2 s or 0x6b not 0x28 | if the teardown was verified: silent but powered; the series stops |
| `codec silence not confirmed after a tone: cutting the codec rail`, `codec rail forced off: <ret>`, `ending this boot via the watchdog`, `fails: codec-not-quiet` | teardown not verified **and** codec not off | LDO34 off sent directly (rail closed for the boot), CL0 watchdog final stop -> reset ~30 s later, shim bounce to Lineage |
| `fails: ldo34-on-count` | the tone did not add exactly one LDO34 on | |
| `fails: clkout0-restore` | CLKOUT0 not back to the value found | 26 MHz stays on the pad into an unpowered codec until the reboot (harmless, but report) |
| `tone N starts M ms late` | system busy | informational |
| owner hears nothing, all PASS | tone in the codec but no sound at the jack (plug not fully in, HPOUT2 not the jack on this board, or the tone generator level/frequency differs from the datasheet) | report the recording; next step A4b or HPOUT2 status registers |
| tone audible but not 1 kHz in the recording | the tone generator frequency follows SAMPLE_RATE_1/SYSCLK differently than assumed | report the measured frequency |

The per-tone PASS/FAIL line and the overall line are the result; a
failed tone stops the series (no further tone) and the overall line reads
`audio selftest A4a: FAIL tones_passed=N/3 ... stopped: <tone line>`.

## 10. Recovery

As A3 (`audio-a3.md` section 10): the ramdisk reboots at 600 s; the A2
watchdog deadline at 700 s; a panic ends in a reset; if the phone does not
come back, owner force restart (Power + Vol Down ~7-10 s), the shim
bounces to Lineage, restore bright RECOVERY `8763860c`. A4a leaves no
persistent state: the codec registers are volatile (and power-cycled after
every tone), LDO34 is volatile PMIC state, CLKOUT0 is restored after every
tone and reset by SBoot anyway, nothing is written to storage. The
emergency rail cut ends the boot by itself (watchdog final stop, reset
about 30 s later). If a tone does not stop (it cannot by design: 3 s, then
teardown, then power off), unplugging the headset silences it; the boot
ends at 600 s at the latest.

## 11. Running it

The usual ROM-RAM procedure (as A3, `audio-a3.md` section 11): flash the
pack to RECOVERY, `adb reboot recovery`, serial `CROWNLTE-UFS-READY-1`,
`CROWNLTE-UFS-PROBE-1`, `CROWNLTE-ROMRAM-START-1`; Lineage boots from RAM.
**Physical help needed: a wired 3.5 mm headset plugged in before 145 s,
held away from the ears** near the laptop microphone; record from about
140 s to 240 s. A2 at 60 s, A3 at 115 s, tones at 150/190/230 s;
DONE/reboot at 600 s; then the pmsg tail, restore RECOVERY `8763860c`.

## 12. Build and artifacts

Build: `make O=/mnt/ssd/a4/out ARCH=arm64 LLVM=-18 -j3 Image` with
`crownlte-audio-a4.config` (worktree `/mnt/ssd/a4/src`). Full build: 73
warnings, all in `bcmdhd_101_16` (the int7/A3 set); the A4a delta added 0.
W=1 clean (0 warnings) for every new or changed C file:
`exynos9810-audio-a4a.c`, `exynos9810-audio-a3.c`, `acpm/acpm_mfd.c`. A
second `make Image` on the committed tree rebuilt nothing. DTB:
`KSRC=/mnt/ssd/a4/src KO=/mnt/ssd/a4/out rom-ram/src/build-dtb.sh <dts>
<dtb>`; the same command rebuilds the A3 DTB 2cde5160 byte for byte; the
semantic diff A3 -> A4 is only the model string and `/audio-a4a`
(`/mnt/ssd/a4/dtb/a3-to-a4.semantic.diff`). C2 properties absent,
`c2-quarantine@ff607000` reserved no-map, memory-region kept.

**Current: fix round 1 (r1).**

| Item | sha256 |
|---|---|
| `/mnt/ssd/a4/ko-audio-a4-r1/arch/arm64/boot/Image` (15a8a3b9f) | fa248218d5a65ba48e3dc5260cc544fafb890943334d2bf38803d3ab4b8684bc |
| `exynos9810-crownlte-romram-v23a-int7-audio-a4.dtb` (unchanged) | ad7c347bb08a8d250f77b507c52cddad745f673484935610a49e31b2df93b475 |
| `arch/arm64/configs/crownlte-audio-a4.config` (= `.config`, unchanged) | f3bc700eb9fb6f593208fd3418211d747b4377ee04f7684535f369a6262176eb |
| `rom-ram/pack-romram-audio-a4-r1/recovery.img` (68149248 bytes) | 51d5361b212730cb8f66ac8113f8ab33648fdf7908a258232f36c5f4885b8d8a |

r1 pack: as below with `KO=/mnt/ssd/a4/ko-audio-a4-r1`, loader b73d749c,
script `/mnt/ssd/a4/scripts/pack-a4-r1.sh`. Fix round 1 build:
incremental, 0 new warnings; W=1 clean for `exynos9810-audio-a4a.c`,
`exynos9810-audio-a3.c`, `cs47l92-tables.c`; config unchanged; a second
`make Image` rebuilt nothing. PC copy:
`C:\Users\Patrick\tools\trial-romram-20261104\audio-a4-r1\` (recovery.img,
manifest.json, PROVENANCE.txt; sha256 verified).

Superseded, do not run: r0 Image ce60d467 (33fdb9df0), pack
`rom-ram/pack-romram-audio-a4` recovery d2b12138 (PC copy of its
recovery.img deleted).

r0 build and pack (the r1 pack uses the same env):

Pack: `rom-ram/src/pack-rom-ram.py rom-ram/pack-romram-audio-a4 ad7c347b...`
with `KO=/mnt/ssd/a4/ko-audio-a4`,
`DTB_NAME=exynos9810-crownlte-romram-v23a-int7-audio-a4.dtb`,
`SHIM=bbea9590b`, `RAMDISK=rom-ram/build-32/diagnostic-initramfs.cpio.gz`
(82771399), loader 1538d55c, parent RECOVERY a8198be0, restore RECOVERY
8763860c (script `/mnt/ssd/a4/scripts/pack-a4.sh`, the env of
`pack-romram-audio-a3-r4`). The image holds the device MAC addresses
(ramdisk EFS_RO_DIR): mode 0600, never publish. No ABOX firmware inside.
PC copy: `C:\Users\Patrick\tools\trial-romram-20261104\audio-a4\`
(recovery.img, manifest.json, PROVENANCE.txt; sha256 verified).

## 13. Risks

- R1: first audible output and first codec clock (MCLK, FLL, SYSCLK) on
  6.12. The level is capped at -40 dB digital (section 4); with the
  headset away from the ears the sound is quiet. The tone generator's
  exact amplitude and waveform are not in the mainline code; the budget
  assumes full scale.
- R2: CLKOUT0 is a PMU register outside pd-aud. The values and masks are
  4.9's (`ra_enable_clkout()`); A4a refuses to re-route a CLKOUT0 that is
  already running with another source and restores what it found. CLKOUT0
  may be configured by SBoot differently from 4.9's view; the found value
  is logged at probe and every tone.
- R3: direct codec writes instead of DAPM: correct only if the sequence
  matches what `madera.c` does; the order follows `madera_fllhj_enable()`/
  `_disable()`, `madera_set_sysclk()`, the DAPM power order (supplies,
  PGA, mixer, output) and `madera_hp_ev()`/`madera_out_ev()` delays. Any
  read-back mismatch stops before the outputs are enabled.
- R4: HP2 short-circuit protection stays disabled (vendor patch value
  0x4a1 = 0, as 4.9); the SC flags may therefore never latch. At 10 mVrms
  a shorted jack draws negligible current.
- R5: no accessory detect: A4a cannot see whether a headset is plugged;
  the jack registers are logged read-only (detection circuit off). The
  tone plays whether or not the headset is in.
- R6: CTRL_UPD (0x172 bit 15) read-back and the tone generator frequency
  (1 kHz assumed for SYSCLK 98.304 MHz / SAMPLE_RATE_1 48 kHz) are not
  verified by the code; the recording shows the frequency.
- R7: LDO34 cycles 6 times in this boot (budget 7). Each cycle keeps every
  A3 guard; the 20 ms off-to-on gap is irrelevant at 40 s spacing.
- R9 (fix round 1): DRE/EDRE semantics come only from the 4.9 header and
  controls (no datasheet in the tree). A4a turns the HPOUT2 bits off for
  the tone, so the level budget does not depend on what DRE does; the
  reset value of the OUT1/OUT3 bits is only logged. The mainline regmap
  default 0x003f for 0x440/0x448 is a cache value; A4a always reads the
  hardware (cache bypassed).
- R8: the A2/A3 risks (`audio-a3.md` section 13) apply unchanged; A4a
  shares the codec and the rail with A3 but runs only after A3 finished
  and passed.

## 14. Fix log

### Fix round 1 (Sol R1 on 341e8271c: CHANGES)

| # | Finding | Fix | Commit |
|---|---|---|---|
| 1 | MEDIUM `audio-a4.md`:154, `exynos9810-audio-a4a.c`:231: "DRE/EDRE (off)" unsupported; 4.9 `cs47l92-tables.c`:292-293 lists 0x440/0x448 = 0x003f, A4a neither read nor disabled them, so a reset could leave level-dependent analogue gain active | mainline tables/header get the two registers and their bits as 4.9 (readable, default 0x003f); A4a saves/logs both before every tone, clears only DRE2L/R_ENA and EDRE_OUT2L/R_THR1_ENA (mask 0x000c) before the outputs are enabled, reads back, restores + verifies with the other saved registers after the outputs are off; the write guard became a per-register allowed-bits list (0x000c for 0x440/0x448); level budget restated with DRE/EDRE off (sections 3.2, 3.4, 4) | f811619b4, 15a8a3b9f |
| 2 | LOW `exynos9810-audio-a4a.c`:501: `a4a_wait_lock(false)` in the teardown overwrote `t->lock_us`, so `lock_us_max` reported unlock timing | `lock_us` is recorded only when waiting for lock | 15a8a3b9f |
