# crownlte 6.12: audio stage A6, the Star-Madera card on hardware

Branch `crownlte-audio-a6` from integration-13 r1 d25685abe. **Build only; not run on the phone.**
Input: the first hardware run of the A5/A5b card, trial eff2-r2 (int13 + eff2) on 2026-11-15,
logs on gekko in `/mnt/ssd/trials/eff2-r2-hw1/` (private: device data, never publish).
Second hardware run (audio-a6 r1 on int14, serial kmsg): the cap fix worked, then the card failed
closed on `control "HPOUT1L Input 1" not found`: section 12, fixed in r2. Sol R3 on cafdc9ffe
(the r2 mode-control names, the checker's naming model): section 13, fixed in r3.

## 1. What the hardware run showed

| Time (s) | Line | Meaning |
|---|---|---|
| 21.60 | `audio selftest A3: PASS ...` | codec self-test fine |
| 21.83 | `madera spi2.0: IN1AL Illegal inmode 2 ignored`, `IN2AL ...` | section 4 |
| 21.89 | `audio A5: HPOUT2 Digital Volume: limit 48 failed: 1` | section 2 |
| 21.95 | `ASoC: failed to register soundcard -16` | section 3 |
| 21.96 | `audio selftest A5: FAIL card=not-registered (-16)` | |
| 28.17 | `ABOX service running: register cache synced, config replayed (attempt 1)` | ABOX side fine |
| 136.38 | `audio selftest PM: PASS cycle_ms=223 ...` | int10 audio suspend fine |

There were two independent bugs. The log line points at the first (the cap), but the `-16` came from
the second (ALSA minors), and only the second keeps the card from registering. The first alone would
not have: ASoC accepts a positive late_probe return, so with dynamic minors the card would have
registered with late_probe cut short (the later volume controls not limited, no register check, no
MICBIAS configuration, no jack notifier). Section 6 models both.

## 2. Bug 1: the HPOUT2 cap treated "changed" as a failure

`a5_wrap_controls()` calls `snd_soc_limit_volume(card, name, max)` for every capped volume (HPOUT2
Digital Volume and the 8 HPOUT2L/R Input 1-4 volumes: 9 controls). The same `a5_wraps[]` list also
holds the 24 output-gate entries (HPOUT1L/R, HPOUT3L/R, SPKDAT1L/R Input 1-4: mixer sources that
accept only "None"); the first A6 report described only the 9 capped volumes (section 12). In this 6.12 that returns
`snd_soc_clip_to_platform_max()`, which reads the control, clips each channel to `platform_max` and
returns the control's `put()`. `snd_soc_put_volsw()` returns **1 when it changed a register**. The
CS47L93 reset value of DAC_DIGITAL_VOLUME_2L/2R is 0x80 (0 dB), above the cap 0x30 (-40 dB), so the
clip changed it, `put()` returned 1, and A5's `if (ret)` called it a failure: `limit 48 failed: 1`.

`a5_late_probe()` then returned 1. ASoC (`snd_soc_card_late_probe()`) only treats `< 0` as an
error, so the bind went on with the rest of late_probe skipped: no register check, no other
wrappers, no MICBIAS configuration, no jack notifier. It was `snd_card_register()` (section 3) that
then refused the card; without the minors problem it would have registered in that state.

**Fix** (`sound/soc/samsung/crownlte/star-a5.c`):

- `a5_wrap_controls()`: only `ret < 0` from `snd_soc_limit_volume()` fails; `ret > 0` logs `boot
  value above the cap, clipped to N`.
- New `a5_limit_readback()`: right after the limit, the control is read back through its own
  `get()` (the codec registers via the regmap). Every channel must be within `[0, cap]`, else
  `-EIO` (a read error is passed on).
- Then, as before, `a5_check_codec(s, A5_CHK_FIX, ...)` reads every capped register (DAC volumes
  0x419/0x41D, all HPOUT2 mixer input volumes, the gated mixer sources and output enables), brings
  any value down and reads it back.
- **r1 (Sol A6 R1-S1): the hardware, not only the cache.** These registers are cached, and regmap
  updates the cache before the SPI write, so the control read-back and the register check above
  both read the cache: a write the codec ignored would leave it at 0x80 while both see 0x30. Then
  `a5_check_codec(s, A5_HW_EXACT, ...)` reads every capped field again with
  `regmap_read_bypassed()`: the hardware value must equal the cache and be within the limit; a
  mismatch or a read error fails closed. `regmap_read_bypassed()` reads under the regmap lock (it
  cannot interleave with a cached write) and does not touch the global bypass flag. It runs in
  late_probe, before `snd_card_register()` creates any device node and before DAPM runs, so nothing
  writes these registers in between the cached and the hardware read. It lifts cache-only for the
  read, so the hardware modes run only while the card holds the codec powered and it is not
  quarantined (else -EBUSY).
- The A5 self-test adds the hardware check in the race-free form `A5_HW_LIMIT` (hardware within the
  limit; every concurrent writer is held to the limits): result field `hw_cap=<err>/<count>`, FAIL
  reason `hpout2-cap (hardware)`.
- **A real failure fails closed**: an I/O error, a value still above the cap, or a capped control
  that is missing now goes through `a5_fail_closed()`. That mutes, quarantines the codec (extcon
  stopped, IRQ off, both regmaps cache-only, DSP work drained), cuts the LDO34 rail with the
  verified off, and blocks audio for the boot. The card is not registered. Before A6 a failed
  register check at registration only refused the card.
- `a5_card_remove()`: forgets the wrapped kcontrols (the card frees them), and after a fail-closed
  keeps the codec's runtime-PM hold, so no suspend callback runs on a quarantined codec.

**Audit** (r1, Sol A6 R1-S3: the first version wrongly said A2/A3/A4a had no such calls and left
out extcon-madera). Every update-bits-style call in the audio code is listed in the appendix
(section 11), with how its result is used and why. Summary:

| Code | Sites | Result checked / returned / tested < 0 | Ignored on purpose |
|---|---|---|---|
| `star-a5.c` | 15 | the limit (**the bug**, fixed), the cap write-down, MICBIAS, MCLK1 on/off; put results returned to ALSA (1 = changed is the put contract) | best-effort output-off writes (fail-closed before the rail cut, UAIF0 stream end, shutdown) and the MCLK1 restore inside a failing on |
| `abox-a5.c` | 18 | DAI ops return regmap results to ASoC; the flush event tests `< 0`; UAIF startup checked | SIF format field (the IPC after it reports), UAIF_MODE (its CTRL1 sibling reports), SPK enable at shutdown |
| `exynos9810-abox-a2.c` | 6 | none | all: PMU ABOX CPU on/off requests, each verified by polling ABOX_CPU_STATUS |
| `exynos9810-audio-a4a.c` | 4 | all (CLKOUT0, read back) | none |
| `exynos9810-audio-a3.c` | 0 | n/a (ACPM rail calls only) | n/a |
| `extcon-madera.c` | 65 | HPOUT2 clamp, OUTPUT_ENABLES clamp/restore, HPDET/moisture start, MICD ADC | detection configuration writes (4.9 code): a failure mis-detects, never raises a volume or enables an output |
| `madera.c` (A6-touched functions) | 7 | the A6 IN_MODE switch and the mux (`< 0`) | probe-time input mode bits and the input mute (mainline style) |

Only one site tested a result that can be 1 as a failure: the limit in `a5_wrap_controls()`.

## 3. Bug 2: static ALSA minors cannot hold the 4.9 PCM table (`-16`)

int13 has `# CONFIG_SND_DYNAMIC_MINORS is not set`. With static minors a card gets 32 minors:
PCM playback devices 0-7 (minors 16-23), capture 0-7 (24-31), compress 0-1 (2-3); the minor is
`(card << 5) | (type + device)`. The 4.9 table the HAL needs has capture devices 8-14 (WDMA0-4,
VTS) and compress devices 5 and 24. Capture device 9 maps to `(0 << 5) | (24 + 9)` = 33 =
`SNDRV_MINOR_TIMER` (`/dev/snd/timer`, registered at boot), so `snd_register_device()` returns
-EBUSY and `snd_card_register()` fails: `failed to register soundcard -16`. PCM devices register
before compress devices (the device list is sorted by type); the compress devices would then fail
with -EINVAL. The 4.9 kernel had `CONFIG_SND_DYNAMIC_MINORS=y`.

**Fix:** `SND_SOC_SAMSUNG_CROWNLTE_A5` selects `SND_DYNAMIC_MINORS` (Kconfig), and
`arch/arm64/configs/crownlte-audio-a6.config` = `crownlte-int13.config` through `olddefconfig`. The
whole diff is:

```
-# CONFIG_SND_DYNAMIC_MINORS is not set
+CONFIG_SND_DYNAMIC_MINORS=y
+CONFIG_SND_MAX_CARDS=32
```

Device nodes keep their names (`/dev/snd/pcmC0D9c`, `comprC0D5`, ...); ueventd creates them by
name, as on 4.9. No build or model before this run could see it: it is a sound-core registration
detail that only the real `snd_card_register()` hits.

## 4. `IN1AL/IN2AL Illegal inmode 2 ignored`: it matters (capture)

The 4.9 DT has `cirrus,inmode = <2 2 0 0 2 2 1 1>`: IN1 and IN2 have a digital mic on the A side
(2 = MADERA_INMODE_DMIC) and an analogue input on B. Mainline `madera_configure_input_mode()`
does not accept DMIC, so it skipped IN1A and IN2A entirely: neither DMIC_SUP (`cirrus,dmic-ref`)
nor IN_MODE was written. Mainline `madera_inmux_put()` never switches IN_MODE either. 4.9 set
IN_MODE digital for a DMIC A side at probe, and on CS47L92/93 switched it with the left mux
(A = digital, B = analogue, no gang). Without that, the sub mic (DMIC2 on IN2A, the card route
`DMIC2 -> IN2ALN/IN2ALP`) records nothing. Playback and the headset mic (IN1B, analogue) are not
affected.

**Fix** (`sound/soc/codecs/madera.c`, limited to CS47L92/CS47L93 by `madera_dmic_inmode()`; other
codecs keep the mainline behaviour): `madera_configure_input_mode()` accepts DMIC on the A side and
sets IN_MODE digital together with DMIC_SUP for IN1/IN2 at the codec probe. The warnings are gone
for this DT.

**r2 correction.** A6 also made `madera_inmux_put()` switch IN_MODE with the mux. That was wrong in
mainline: cs47l92 has its own mode muxes "INnL/INnR Mode" (Analog/Digital; one shared control "INn
Mode", section 13) on that bit, so a raw write left
DAPM routing the input through the digital pins (IN1ALN) while the hardware was analogue: the
headset mic's MICBIAS2A (HEADSETMIC -> IN1BLN) would never be powered. Removed. The probe-time
IN_MODE stays: it is written before DAPM reads the mux state. At run time the 4.9 behaviour comes
from the 4.9 input mux controls the HAL sets, which mainline does not have (section 12.4).

New codec writes: IN1L_CONTROL / IN2L_CONTROL IN_MODE (bit 10) and DMIC_SUP at the codec component
probe (card registration); at run time only through the DAPM controls. Inputs only; no output,
volume or PMIC write.

## 5. `madera-extcon` in devices_deferred with an empty reason: benign, now labelled

The madera MFD creates the `madera-extcon` cell at boot. Its probe defers until the Star-Madera
card is instantiated, and star-a5 binds it right after the card registers (`device_attach()`).
In eff2-r2 the card never registered, so it stayed deferred for the boot. Every retry returned
before any codec access, so it was benign. The empty reason was a plain `-EPROBE_DEFER`.

**Change** (`drivers/extcon/extcon-madera.c`): both waits use `dev_err_probe()`, so
`devices_deferred` shows `waiting for the madera IRQ chip` or `waiting for the sound card (bound
once it registers)`. The quarantine check moved first: after a fail-closed the probe ends with
-ENODEV instead of deferring forever. With the card registering, the device binds at ~21 s, as
designed.

## 6. Host model: boot value above the cap

`tools/testing/crownlte/a6-cap-model.py` (r1) models the registration path with the regmap cache
and the codec hardware as separate values: a regmap write updates the cache, then the hardware; an
SPI error returns -EIO with the cache already updated; an ignored write returns 0 with the hardware
unchanged. `get()` and the register check read the cache, `regmap_read_bypassed()` the hardware.
The helpers are the 6.12 ones (`snd_soc_limit_volume()` -> clip -> `put()` returning 1 on a
change), and the real callers: `snd_soc_card_late_probe()` treats only `< 0` as an error, and
`snd_card_register()` fails with static minors. Two controls in `a5_wraps[]` order ("HPOUT2
Digital Volume" stereo cap 0x30, a mixer input volume mono cap 0x20), boot values below/at/above
the cap, 0x80 and the maximum (180 combinations), each with no fault or one of: get() error in the
limit or the read-back, write error, cached read error in the register check, bypassed read
error, an ignored write per channel.

| Variant | Result |
|---|---|
| A5 (int13) + static minors | all 180 fault-free boots refused by `snd_card_register()` (-EBUSY), the within-cap ones included: the hardware refusal came from the minors |
| A5 + dynamic minors | 153 fault-free above-cap boots register, with the later controls not limited and the register check skipped (late_probe returned 1, accepted) |
| A6 (ea5b28cf5) + dynamic minors | 252 ignored-write cases register the card with the hardware above the cap (Sol A6 R1-S1) |
| A6 r1 + static minors | all 180 refused (-EBUSY): the minors fix is needed |
| **A6 r1 + dynamic minors** | **2160 cases, 0 failures**: no fault -> registered, hardware and cache within the cap; every fault that leaves the hardware cap unproven (any I/O error, an ignored write on a channel that booted above the cap) -> not registered, failed closed; never registered with the hardware above the cap |

The model fails itself if it stops reproducing any of the four known defects.

## 7. Build and tests

Tree `crownlte-audio-a6`, `O=/mnt/ssd/a6/out`, `make ARCH=arm64 LLVM=-18`, config
`crownlte-audio-a6.config`.

- **Full Image** from an empty output directory: rc 0. Its 73 warnings are all in the vendor Wi-Fi
  driver `bcmdhd_101_16`, as int13; none elsewhere. A rebuild after the W=1 pass gives 0 warnings,
  and a second `make` compiles nothing.
- **W=1** (forced rebuild) of `star-a5.c`, `abox-a5.c`, `madera.c`, `extcon-madera.c` and
  `sound/core/sound.c` (now built with dynamic minors): 0 warnings, 0 errors.
- **DTBs:** all 18 int13 DTBs rebuilt from this tree (`rom-ram/src/build-dtb.sh`) are byte-identical
  to `/mnt/ssd/int13/dtb` (no DTS change). Trial DTB `exynos9810-crownlte-romram-v23a-int13`
  6098aca9...
- **Host model** `tools/testing/crownlte/a6-cap-model.py`: PASS (section 6).

## 8. Test plan (owner, hardware; nothing was run)

Vehicle: ROM-RAM `pack-romram-audio-a6` (int13 trial DTB), as eff2-r2.

1. Boot, no headset:
   - `audio A5: HPOUT2 Digital Volume: boot value above the cap, clipped to 48` (expected: the reset
     value is 0 dB), then `HPOUT2 cap 0x30 (-40 dB) and mixer input cap 0 dB in place and
     verified`, then `card "Star-Madera" registered at ~21000 ms`.
   - No `Illegal inmode` lines.
   - `ls /dev/snd`: pcmC0D0p..C0D7p, pcmC0D8c..C0D14c, pcmC0D15p, comprC0D5, comprC0D24, controlC0
     (minor numbers are now dynamic).
2. `cat /sys/kernel/debug/devices_deferred`: no `madera-extcon` (bound). `ls /sys/class/extcon`
   lists the madera extcon, and `getevent -lp` shows its input device.
3. `audio selftest A5: PASS ... capture_paths=5/5 accdet=running` at ~90 s.
   `tinymix "HPOUT2 Digital Volume"` <= 48 / 48.
4. Sub mic: `tinymix "IN2L Mux" A` (r3: also sets `"IN2 Mode"` Digital, check with `tinymix "IN2
   Mode"`), record on the HAL's main/sub mic route, signal present; `tinymix "IN2L Mux" B` ->
   `"IN2 Mode"` Analog, and back, without errors. Headset mic: `"IN1L Mux"` B -> `"IN1 Mode"`
   Analog and `"IN1L Analog Mux"` B; recording has signal. (There is no "IN1L Mode"/"IN2L Mode"
   control: section 13.)
4b. r3: the self-test prints the card's kcontrol names (`audio selftest A5: kcontrols: ...`, then
   `... N total`); copy the serial log to gekko and run `tools/testing/crownlte/a6-names-check.py
   <tree> --kcontrols <log>`: it lists names expected but absent and present but not expected.
4a. r2: the registration lines `... in place and verified in cache and hardware ...` with no `not
   found`; the self-test lines `capture path <name> (<bias>): ... : ok` for all five and
   `capture_paths=5/5`; no `missing control` line other than the five amp/MICBias ones.
5. Then the A5b test plan (`audio-a5b.md` section 8), with the owner and a headset held away from
   the ears.

## 9. Commits and artifacts

| Commit | Content |
|---|---|
| a90db42cf | star-a5: the volume limit accepts 1, read back, fail closed (section 2) |
| 007921201 | Kconfig selects SND_DYNAMIC_MINORS; `crownlte-audio-a6.config` (section 3) |
| 10dbcfb6c | madera: CS47L92/93 DMIC on the A side of IN1/IN2 (section 4) |
| 6a40234b4 | extcon-madera: deferral reasons, quarantine check first (section 5) |
| ca5c984e4 | this document and the host model |
| (next) | this artifacts section (documentation only) |

Kernel build dir `/mnt/ssd/a6/ko` (`SHA256SUMS`):

| File | sha256 |
|---|---|
| Image | `ef5fc074c272f52825e24b8b7c757f0edd88f4e44b1b87430285ab285b135c2a` |
| config (`crownlte-audio-a6.config`) | `29ab86cf7924f8374309a87947d14f1de210f8ae1c467d8ef039163e020f0bad` |
| DTB trial `exynos9810-crownlte-romram-v23a-int13` (= int13) | `6098aca9437fd9dacc69ac5eb97676d57495f1b692bbb1a97a0f3afffaba4af2` |

Pack `rom-ram/pack-romram-audio-a6` (`/mnt/ssd/a6/pack-a6.sh`; shim bbea959, ramdisk build-37
`8c6bdaee...`, parent a8198be0, restore RECOVERY 8763860c, loader `d75e4649...`, mode 0600,
68149248 bytes). It contains device data: do not publish.

| File | sha256 |
|---|---|
| recovery.img | `beeed4476a152d77f469b4ef146a0d14ab57ea790b15bd59e7f5693c238f81d9` |
| manifest.json | `b19366dd138d474ce30873b33e61321db85290e88d37574f5752476d1e0e1037` |
| PROVENANCE.txt | `93838795a8607c972fb8873aae6b6eec2e81b0015aeb554c119431cc97f19e8a` |

PC copy with `SHA256SUMS`: `C:\Users\Patrick\tools\trial-romram-20261104\audio-a6\`, all
three verified there.

### r1 (Sol A6 R1)

| Commit | Content |
|---|---|
| 5ae34a53e | star-a5: the cap verified in the codec hardware (cache-bypassed reads), fail closed |
| 2c70d1cea | model (cache/hardware, real callers), doc corrections, audit appendix, ledger |
| (next) | these r1 artifacts (documentation only) |

Build: W=1 (forced) on `star-a5.c`, `abox-a5.c`, `madera.c`, `extcon-madera.c`: 0 warnings, 0
errors; Image rc 0 with 0 warnings (incremental), a second `make` compiles nothing; the 18 int13
DTBs rebuilt again, byte-identical; host model PASS (2160 cases).

| File | sha256 |
|---|---|
| Image (`/mnt/ssd/a6/ko-r1`) | `0eae1003e48b354bd808bfdea434b51b2f7914396ab0306e7e468614e0892d68` |
| config (unchanged) | `29ab86cf7924f8374309a87947d14f1de210f8ae1c467d8ef039163e020f0bad` |
| DTB trial (= int13) | `6098aca9437fd9dacc69ac5eb97676d57495f1b692bbb1a97a0f3afffaba4af2` |
| `rom-ram/pack-romram-audio-a6-r1/recovery.img` (loader `22e32808...`, 0600) | `e1477b5172aed21c49037b2689c572b1f75ef31b01cb45512afc961fb31a0929` |
| manifest.json | `fad4c7e2444b37adc68bf1a656e57a998ae6d75835814d37e71bed4f2be71848` |
| PROVENANCE.txt | `93aa6a11b7c8f9536f2d4d11f745a7da8bbf578ad1269701091732c00a6f51bd` |

PC copy with `SHA256SUMS`: `C:\Users\Patrick\tools\trial-romram-20261104\audio-a6-r1\`, all
three verified there. `pack-romram-audio-a6` is superseded: do not run.

### r2 (the audio-a6 r1 hardware run on int14)

| Commit | Content |
|---|---|
| a8cfaad8f | star-a5: the output gate wrapped after the DAPM widgets; 4.9 input mux names; capture paths; madera: the raw IN_MODE write removed |
| f08b51694 | `a6-names-check.py`, the model, this document (section 12, ledger round 2, appendix for r2) |
| (next) | these r2 artifacts (documentation only) |

Build: W=1 (forced) on `star-a5.c`, `abox-a5.c`, `madera.c`, `extcon-madera.c`: 0 warnings, 0
errors; Image rc 0, 0 warnings, a second `make` compiles nothing; the 18 int13 DTBs rebuilt,
byte-identical; `a6-names-check.py` PASS and `--mutations` 8/8; `a6-cap-model.py` PASS (11520
cases).

| File | sha256 |
|---|---|
| Image (`/mnt/ssd/a6/ko-r2`) | `3b2057b45e33d888cdbb52e9b7369ff3831035906262e05ea60637a53596bf4d` |
| config (unchanged) | `29ab86cf7924f8374309a87947d14f1de210f8ae1c467d8ef039163e020f0bad` |
| DTB trial (= int13) | `6098aca9437fd9dacc69ac5eb97676d57495f1b692bbb1a97a0f3afffaba4af2` |
| `rom-ram/pack-romram-audio-a6-r2/recovery.img` (loader `80fae904...`, 0600) | `0401d7620973b91de92918574328187229276b595f038548208a95536734546d` |
| manifest.json | `a6698fc580774779bd1356d4edcb1d1fc43394ea08e67e709b19af208ec45dcd` |
| PROVENANCE.txt | `a6a357e2d410f6cce0152956e4ea561bae1d8a11fe93cdefc60bd44ae9f2d4c8` |

PC copy with `SHA256SUMS`: `C:\Users\Patrick\tools\trial-romram-20261104\audio-a6-r2\`, all
three verified there. `pack-romram-audio-a6-r1` and `pack-romram-audio-a6` are superseded: do not
run.

### r3 (Sol A6 R3)

| Commit | Content |
|---|---|
| d44a1c728 | star-a5: aliases target the shared "IN1 Mode"/"IN2 Mode"; the self-test kcontrol dump |
| 08000b645 | `a6-names-check.py` with the 6.12 sharing/naming rules; this document (section 13, ledger round 3, appendix for r3) |
| (next) | these r3 artifacts (documentation only) |

Build: W=1 (forced) on `star-a5.c`, `abox-a5.c`, `madera.c`, `extcon-madera.c`: 0 warnings, 0
errors; Image rc 0, 0 warnings, a re-make compiles nothing; the 18 int13 DTBs rebuilt,
byte-identical; `a6-names-check.py` PASS, `--mutations` 11/11; `a6-cap-model.py` PASS.

| File | sha256 |
|---|---|
| Image (`/mnt/ssd/a6/ko-r3`) | `81c745abb4624ea98407e7067526b328c87dfa6754e4210f96b373e5e7add2c0` |
| config (unchanged) | `29ab86cf7924f8374309a87947d14f1de210f8ae1c467d8ef039163e020f0bad` |
| DTB trial (= int13) | `6098aca9437fd9dacc69ac5eb97676d57495f1b692bbb1a97a0f3afffaba4af2` |
| `rom-ram/pack-romram-audio-a6-r3/recovery.img` (loader `fcdaf092...`, 0600) | `2186e23d5c55d4db623d540590a4e526ede1902ec6bc5c3e4057ac0e7c6d0287` |
| manifest.json | `e97f72a708cb4234a195358d008b137201c99da3254ad0a3c248948969bb4b4e` |
| PROVENANCE.txt | `1b9b831b902e1507f382ab59ac29270ad807b6c82c677faedb81134e3002c07f` |

PC copy with `SHA256SUMS`: `C:\Users\Patrick\tools\trial-romram-20261104\audio-a6-r3\`, all
three verified there. For the next run use r3 (r2, r1 and the first pack are superseded).

## 10. Fix ledger

### Round 1 (Sol A6 R1 on ea5b28cf5: CHANGES, 1 blocker + 2 nits)

| Item | Finding | Change | Evidence |
|---|---|---|---|
| S1 [blocker] | the read-back and the register check read the regmap cache; a write the codec ignored passes both | `star-a5.c`: `enum a5_chk`, `a5_cap_field()`/`a5_check_codec()` hardware modes with `regmap_read_bypassed()`; late_probe `A5_HW_EXACT` (hardware == cache, within the limit) before `snd_card_register()`, fail closed on a mismatch or read error; self-test `A5_HW_LIMIT`; hardware modes only with the codec held and not quarantined | model: A6 252 ignored-write cases registered above the cap, A6 r1 0 of 2160 failures |
| S2 [nit] | the model and the doc said A5 refused the card for the positive late_probe return | model: the real `snd_soc_card_late_probe()` (only < 0) and `snd_card_register()` with static/dynamic minors; doc section 1 and 2 corrected | model: A5 + static minors refuses all 180 (also within cap), A5 + dynamic minors registers 153 above-cap boots with the cap stage skipped |
| S3 [nit] | the audit said A2/A3/A4a had no such calls and left out extcon-madera | section 2 summary + section 11 appendix: every site (generated from the source), result use and reason | 115 sites listed |

### Round 2 (audio-a6 r1 hardware run on int14: card failed closed, `"HPOUT1L Input 1" not found`)

| Item | Finding | Change | Evidence |
|---|---|---|---|
| 1 | the 24 output-gate names exist (DAPM mux kcontrols) but only after `snd_soc_dapm_new_widgets()`, which ASoC runs after late_probe; the first A6 report described only the 9 capped volumes | `star-a5.c`: `.dapm` per wrap entry; late_probe: volumes and checks, `snd_soc_dapm_new_widgets()`, gate wrappers, checks again, before `snd_card_register()`; missing name still fails closed | model: A6r1 fails closed at the gate in 720/720 fault-free boots (the run), A6r2 0 failures in 11520 |
| 1b | no check tied the names to the codec tables | `tools/testing/crownlte/a6-names-check.py`: every looked-up name generated from the driver sources, with its phase | PASS; 8/8 mutations caught |
| 3 | self-test capture paths named "INnX PGA" (mainline "INnX") | real chains with micbias, every hop checked as a route | C: 45 widgets, 35 hops |
| 3 | the HAL's "IN1L/IN2L/IN2R Mux" do not exist in mainline | `a5_inmux_aliases[]`: the 4.9 names drive "INnX Analog Mux" and the mode control through DAPM (r2 named it "INnL Mode": wrong, fixed in r3) | A: targets exist; H: 141 HAL names, only the 5 amp/MICBias unresolved |
| 3 | A6's IN_MODE switch in `madera_inmux_put()` bypassed mainline's mode muxes ("INn Mode") | removed (probe-time mode kept) | section 4 |
| 4 | model | gate control, lookup phase, missing-name fault | 2160/2160 missing-name cases fail closed |

### Round 3 (Sol A6 R3 on cafdc9ffe: CHANGES, 1 blocker + 1 should)

| Item | Finding | Change | Evidence |
|---|---|---|---|
| S1 [blocker] | IN1L/IN1R Mode share `&madera_inmode[0]` (IN2: `[1]`), so ASoC creates one control named after the template: "IN1 Mode", "IN2 Mode". r2's aliases targeted "IN1L Mode"/"IN2L Mode", which do not exist: both left-channel aliases would not be added, the HAL could not select the headset mic or switch the sub-mic mode | `star-a5.c` `a5_inmux_aliases[]`: "IN1 Mode", "IN2 Mode"; doc tinymix checks corrected; the sharing checked against 4.9 and the HAL paths (section 13.2) | names check: A ok; on the r2 tree the new checker fails exactly here |
| S2 [should] | the checker named every mux kcontrol after its widget, ignoring shared templates, and passed r2 | `a6-names-check.py`: soc-dapm.h widget macros expanded, templates resolved by pointer identity (array, index) from madera.c/cs47l92.c/abox-a5.c, the 6.12 `dapm_create_or_share_kcontrol()` naming (shared -> template name; mux/demux -> widget; mixer/switch/pga/effect/out_drv -> widget + template; named_ctl; no_wname; prefix) | PASS; 11/11 mutations caught, incl. names invented from the widget (IN1L/IN2L Mode), un-sharing IN1 Mode in cs47l92.c, an unshared mux named after its template |
| S2 (guard) | no ground truth from hardware | A5 self-test dumps the card's kcontrol names; checker `--kcontrols <log>` compares | next hardware run |

## 11. Appendix: every update-bits-style call site in the audio code

Generated from the source (`/mnt/ssd/a6/audit_sites.py`, a6 r3 tree): every call of
`regmap_update_bits()`, `regmap_update_bits_check()`, `regmap_write_bits()`,
`snd_soc_component_update_bits()`, `snd_soc_limit_volume()`, `snd_soc_put_volsw()`,
`snd_soc_dapm_put_enum_double()`, a control's `->put()`/`orig_put()` in A2, A3, A4a,
`extcon-madera.c`, `abox-a5.c`, `star-a5.c`, and the functions A6 touches in `madera.c`. A3 has
none (its codec power goes through the ACPM rail calls). `regmap_*` return 0 or -errno (the
"changed" flag is separate); only the `snd_soc_*`/put calls can return 1. 116 sites.

| Site | Function | Call | Target | Result | Why |
|---|---|---|---|---|---|
| `exynos9810-abox-a2.c:1389` | `a2_cpu_off()` | `regmap_update_bits` | `PMU_ABOX_CPU_OPTION` | ignored | ignored on purpose: PMU ABOX CPU off request (syscon MMIO); the result that counts is read right after, `regmap_read_poll_timeout()` on ABOX_CPU_STATUS, which fails the stop |
| `exynos9810-abox-a2.c:1390` | `a2_cpu_off()` | `regmap_update_bits` | `PMU_ABOX_CPU_CONFIGURATION` | ignored | ignored on purpose: PMU ABOX CPU off request (syscon MMIO); the result that counts is read right after, `regmap_read_poll_timeout()` on ABOX_CPU_STATUS, which fails the stop |
| `exynos9810-abox-a2.c:1549` | `a2_boot_start()` | `regmap_update_bits` | `PMU_ABOX_CPU_CONFIGURATION` | ignored | ignored on purpose: PMU ABOX CPU on request; verified by polling ABOX_CPU_STATUS ON (`abox cpu enable timeout` fails the boot) |
| `exynos9810-abox-a2.c:1551` | `a2_boot_start()` | `regmap_update_bits` | `PMU_ABOX_CPU_OPTION` | ignored | ignored on purpose: PMU ABOX CPU on request; verified by polling ABOX_CPU_STATUS ON (`abox cpu enable timeout` fails the boot) |
| `exynos9810-abox-a2.c:2135` | `a2_work_fn()` | `regmap_update_bits` | `PMU_ABOX_CPU_OPTION` | ignored | ignored on purpose: end-of-test CPU off; verified by polling ABOX_CPU_STATUS, a timeout is logged and a2_finish() reads the PMU back |
| `exynos9810-abox-a2.c:2136` | `a2_work_fn()` | `regmap_update_bits` | `PMU_ABOX_CPU_CONFIGURATION` | ignored | ignored on purpose: end-of-test CPU off; verified by polling ABOX_CPU_STATUS, a timeout is logged and a2_finish() reads the PMU back |
| `exynos9810-audio-a4a.c:433` | `a4a_clkout_on()` | `regmap_update_bits` | `A4A_PMU_CLKOUT0` | checked | checked (0/-errno), then read back (A4a CLKOUT0 select/enable) |
| `exynos9810-audio-a4a.c:436` | `a4a_clkout_on()` | `regmap_update_bits` | `A4A_PMU_CLKOUT0` | checked | checked (0/-errno), then read back (A4a CLKOUT0 select/enable) |
| `exynos9810-audio-a4a.c:459` | `a4a_clkout_restore()` | `regmap_update_bits` | `A4A_PMU_CLKOUT0` | checked | checked (0/-errno) |
| `exynos9810-audio-a4a.c:462` | `a4a_clkout_restore()` | `regmap_update_bits` | `A4A_PMU_CLKOUT0` | checked | checked (0/-errno) |
| `extcon-madera.c:881` | `madera_extcon_hp_clamp()` | `regmap_update_bits` | `MADERA_OUTPUT_ENABLES_1` | checked | checked (0/-errno), logged: the HPOUT2 clamp and the OUTPUT_ENABLES clamp/restore; the restore is also behind the cap check (out_restore_check) |
| `extcon-madera.c:894` | `madera_extcon_hp_clamp()` | `regmap_update_bits` | `edre_reg` | checked | checked (0/-errno), logged: the HPOUT2 clamp and the OUTPUT_ENABLES clamp/restore; the restore is also behind the cap check (out_restore_check) |
| `extcon-madera.c:910` | `madera_extcon_hp_clamp()` | `regmap_update_bits` | `MADERA_HP_CTRL_1L` | checked | checked (0/-errno), logged: the HPOUT2 clamp and the OUTPUT_ENABLES clamp/restore; the restore is also behind the cap check (out_restore_check) |
| `extcon-madera.c:915` | `madera_extcon_hp_clamp()` | `regmap_update_bits` | `MADERA_HP_CTRL_1R` | checked | checked (0/-errno), logged: the HPOUT2 clamp and the OUTPUT_ENABLES clamp/restore; the restore is also behind the cap check (out_restore_check) |
| `extcon-madera.c:921` | `madera_extcon_hp_clamp()` | `regmap_update_bits` | `MADERA_HEADPHONE_DETECT_0` | checked | checked (0/-errno), logged: the HPOUT2 clamp and the OUTPUT_ENABLES clamp/restore; the restore is also behind the cap check (out_restore_check) |
| `extcon-madera.c:945` | `madera_extcon_hp_clamp()` | `regmap_update_bits` | `MADERA_OUTPUT_ENABLES_1` | checked | checked (0/-errno), logged: the HPOUT2 clamp and the OUTPUT_ENABLES clamp/restore; the restore is also behind the cap check (out_restore_check) |
| `extcon-madera.c:1203` | `madera_extcon_set_mode()` | `regmap_update_bits` | `MADERA_MIC_DETECT_1_CONTROL_1` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:1208` | `madera_extcon_set_mode()` | `regmap_update_bits` | `MADERA_ACCESSORY_DETECT_MODE_1` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:1215` | `madera_extcon_set_mode()` | `regmap_update_bits` | `MADERA_MIC_DETECT_1_CONTROL_1` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:1220` | `madera_extcon_set_mode()` | `regmap_update_bits` | `MADERA_MIC_DETECT_1_CONTROL_0` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:1225` | `madera_extcon_set_mode()` | `regmap_update_bits` | `MADERA_MIC_DETECT_1_CONTROL_0` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:1230` | `madera_extcon_set_mode()` | `regmap_update_bits` | `MADERA_HEADPHONE_DETECT_0` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:1235` | `madera_extcon_set_mode()` | `regmap_update_bits` | `MADERA_OUTPUT_PATH_CONFIG_1 + (8 * (info->pdata->output - 1` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:1280` | `madera_micd_adc_read()` | `regmap_update_bits` | `MADERA_MIC_DETECT_1_CONTROL_1` | checked | checked (0/-errno) |
| `extcon-madera.c:1512` | `madera_hpdet_read()` | `regmap_update_bits` | `MADERA_HEADPHONE_DETECT_1` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:1578` | `madera_hs_mic_control()` | `regmap_update_bits` | `addr` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:1600` | `madera_hs_mic_control()` | `regmap_update_bits` | `addr` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:1713` | `madera_hpdet_start_micd()` | `regmap_update_bits` | `MADERA_IRQ1_MASK_6` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:1716` | `madera_hpdet_start_micd()` | `regmap_update_bits` | `MADERA_MIC_DETECT_1_CONTROL_0` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:1719` | `madera_hpdet_start_micd()` | `regmap_update_bits` | `MADERA_MIC_DETECT_1_CONTROL_1` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:1740` | `madera_hpdet_stop_micd()` | `regmap_update_bits` | `MADERA_MIC_DETECT_1_CONTROL_1` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:1754` | `madera_hpdet_stop_micd()` | `regmap_update_bits` | `MADERA_IRQ1_MASK_6` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:1782` | `madera_hpdet_start()` | `regmap_update_bits` | `MADERA_ACCESSORY_DETECT_MODE_1` | checked | checked (0/-errno), the measurement is aborted |
| `extcon-madera.c:1810` | `madera_hpdet_start()` | `regmap_update_bits` | `MADERA_MIC_DETECT_1_CONTROL_0` | checked | checked (0/-errno), the measurement is aborted |
| `extcon-madera.c:1820` | `madera_hpdet_start()` | `regmap_update_bits` | `MADERA_HEADPHONE_DETECT_0` | checked | checked (0/-errno), the measurement is aborted |
| `extcon-madera.c:1837` | `madera_hpdet_start()` | `regmap_update_bits` | `MADERA_HEADPHONE_DETECT_1` | checked | checked (0/-errno), the measurement is aborted |
| `extcon-madera.c:1861` | `madera_hpdet_restart()` | `regmap_update_bits` | `MADERA_MIC_DETECT_1_CONTROL_1` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:1864` | `madera_hpdet_restart()` | `regmap_update_bits` | `MADERA_HEADPHONE_DETECT_1` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:1875` | `madera_hpdet_restart()` | `regmap_update_bits` | `MADERA_MIC_DETECT_1_CONTROL_1` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:1881` | `madera_hpdet_restart()` | `regmap_update_bits` | `MADERA_HEADPHONE_DETECT_1` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:1927` | `madera_hpdet_stop()` | `regmap_update_bits` | `MADERA_HEADPHONE_DETECT_1` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:1937` | `madera_hpdet_stop()` | `regmap_update_bits` | `MADERA_ACCESSORY_DETECT_MODE_1` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:1986` | `madera_hpdet_moisture_start()` | `regmap_update_bits` | `MADERA_HEADPHONE_DETECT_1` | checked | checked (0/-errno), the measurement is aborted |
| `extcon-madera.c:1998` | `madera_hpdet_moisture_start()` | `regmap_update_bits` | `MADERA_ACCESSORY_DETECT_MODE_1` | checked | checked (0/-errno), the measurement is aborted |
| `extcon-madera.c:2016` | `madera_hpdet_moisture_start()` | `regmap_update_bits` | `MADERA_HEADPHONE_DETECT_0` | checked | checked (0/-errno), the measurement is aborted |
| `extcon-madera.c:2031` | `madera_hpdet_moisture_start()` | `regmap_update_bits` | `MADERA_HEADPHONE_DETECT_1` | checked | checked (0/-errno), the measurement is aborted |
| `extcon-madera.c:2057` | `madera_hpdet_moisture_stop()` | `regmap_update_bits` | `MADERA_ACCESSORY_DETECT_MODE_1` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:2066` | `madera_hpdet_moisture_stop()` | `regmap_update_bits` | `MADERA_HEADPHONE_DETECT_1` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:2070` | `madera_hpdet_moisture_stop()` | `regmap_update_bits` | `MADERA_HEADPHONE_DETECT_1` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:2125` | `madera_micd_start()` | `regmap_update_bits` | `MADERA_MICD_CLAMP_CONTROL` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:2137` | `madera_micd_start()` | `regmap_update_bits` | `MADERA_ACCESSORY_DETECT_MODE_1` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:2147` | `madera_micd_start()` | `regmap_update_bits` | `MADERA_MIC_DETECT_1_CONTROL_0` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:2155` | `madera_micd_start()` | `regmap_update_bits` | `MADERA_MIC_DETECT_1_CONTROL_1` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:2166` | `madera_micd_stop()` | `regmap_update_bits` | `MADERA_MIC_DETECT_1_CONTROL_1` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:2182` | `madera_micd_stop()` | `regmap_update_bits` | `MADERA_ACCESSORY_DETECT_MODE_1` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:2193` | `madera_micd_stop()` | `regmap_update_bits` | `MADERA_MICD_CLAMP_CONTROL` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:2205` | `madera_micd_restart()` | `regmap_update_bits` | `MADERA_MIC_DETECT_1_CONTROL_1` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:2207` | `madera_micd_restart()` | `regmap_update_bits` | `MADERA_MIC_DETECT_1_CONTROL_1` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:2742` | `madera_jackdet()` | `regmap_update_bits` | `MADERA_INTERRUPT_DEBOUNCE_7` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:2762` | `madera_jackdet()` | `regmap_update_bits` | `MADERA_INTERRUPT_DEBOUNCE_7` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:2796` | `madera_micd_set_level()` | `regmap_update_bits` | `reg` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:3267` | `madera_extcon_set_micd_clamp_mode()` | `regmap_update_bits` | `MADERA_MICD_CLAMP_CONTROL` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:3272` | `madera_extcon_set_micd_clamp_mode()` | `regmap_update_bits` | `MADERA_INTERRUPT_DEBOUNCE_7` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:3288` | `madera_extcon_add_micd_levels()` | `regmap_update_bits` | `MADERA_MIC_DETECT_1_CONTROL_2` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:3313` | `madera_extcon_add_micd_levels()` | `regmap_update_bits` | `MADERA_MIC_DETECT_1_CONTROL_2` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:3581` | `madera_extcon_probe()` | `regmap_update_bits` | `MADERA_GP_SWITCH_1` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:3592` | `madera_extcon_probe()` | `regmap_update_bits` | `MADERA_GP_SWITCH_1` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:3603` | `madera_extcon_probe()` | `regmap_update_bits` | `MADERA_MIC_DETECT_1_CONTROL_1` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:3610` | `madera_extcon_probe()` | `regmap_update_bits` | `MADERA_MIC_DETECT_1_CONTROL_1` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:3617` | `madera_extcon_probe()` | `regmap_update_bits` | `MADERA_MIC_DETECT_1_CONTROL_1` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:3656` | `madera_extcon_probe()` | `regmap_update_bits` | `MADERA_ACCESSORY_DETECT_MODE_1` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:3708` | `madera_extcon_probe()` | `regmap_update_bits` | `MADERA_INTERRUPT_DEBOUNCE_7` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:3710` | `madera_extcon_probe()` | `regmap_update_bits` | `MADERA_JACK_DETECT_ANALOGUE` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:3846` | `madera_extcon_remove()` | `regmap_update_bits` | `MADERA_MICD_CLAMP_CONTROL` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `extcon-madera.c:3865` | `madera_extcon_remove()` | `regmap_update_bits` | `MADERA_JACK_DETECT_ANALOGUE` | ignored | ignored (4.9 code, kept on purpose): accessory-detection configuration; a failed write only mis-detects a jack/button (no volume, no output enable: those are the checked hp_clamp writes) |
| `star-a5.c:179` | `a5_clkout()` | `regmap_update_bits` | `PMU_CLKOUT0` | checked | on: checked and read back, a failure restores the original (that restore ignored on purpose: already failing); off: returned at the end |
| `star-a5.c:181` | `a5_clkout()` | `regmap_update_bits` | `PMU_CLKOUT0` | checked | on: checked and read back, a failure restores the original (that restore ignored on purpose: already failing); off: returned at the end |
| `star-a5.c:187` | `a5_clkout()` | `regmap_update_bits` | `PMU_CLKOUT0` | ignored | on: checked and read back, a failure restores the original (that restore ignored on purpose: already failing); off: returned at the end |
| `star-a5.c:192` | `a5_clkout()` | `regmap_update_bits` | `PMU_CLKOUT0` | returned | on: checked and read back, a failure restores the original (that restore ignored on purpose: already failing); off: returned at the end |
| `star-a5.c:352` | `a5_uaif0_shutdown()` | `snd_soc_component_update_bits` | `MADERA_OUTPUT_ENABLES_1` | ignored | ignored on purpose: best-effort HPOUT2 off at the end of the last UAIF0 stream (DAPM also powers it down) |
| `star-a5.c:484` | `a5_wrap_put()` | `orig_put` | `u` | returned | returned to ALSA: a put returns 1 = changed (correct) |
| `star-a5.c:551` | `a5_wrap_controls()` | `snd_soc_limit_volume` | `w->name` | checked (< 0) | **the A6 bug** (`if (ret)` treated 1 = changed as a failure), fixed: only < 0 fails, then read-back and the hardware check |
| `star-a5.c:608` | `a5_imp_vol_put()` | `snd_soc_component_update_bits` | `reg` | returned | returned to ALSA as the put result (1 = changed, correct) |
| `star-a5.c:724` | `a5_dre_put()` | `snd_soc_put_volsw` | `u` | returned | returned to ALSA after the DAPM unlock (put result, correct) |
| `star-a5.c:806` | `a5_cap_field()` | `regmap_update_bits` | `reg` | checked | checked: the cap write-down, then cached and (A6 r1) hardware read-back |
| `star-a5.c:928` | `a5_fail_closed()` | `regmap_update_bits` | `MADERA_DAC_DIGITAL_VOLUME_2L` | ignored | ignored on purpose: best-effort mute/outputs off before the quarantine and the verified LDO34 cut, which are the guarantee |
| `star-a5.c:930` | `a5_fail_closed()` | `regmap_update_bits` | `MADERA_DAC_DIGITAL_VOLUME_2R` | ignored | ignored on purpose: best-effort mute/outputs off before the quarantine and the verified LDO34 cut, which are the guarantee |
| `star-a5.c:932` | `a5_fail_closed()` | `regmap_update_bits` | `MADERA_OUTPUT_ENABLES_1` | ignored | ignored on purpose: best-effort mute/outputs off before the quarantine and the verified LDO34 cut, which are the guarantee |
| `star-a5.c:1207` | `a5_micbias_config()` | `regmap_update_bits` | `a5_micbias[i].reg` | checked | checked, read back |
| `star-a5.c:1287` | `a5_inmux_put()` | `->put` | `v` | checked | checked `< 0`; a positive result (changed) is collected and returned to ALSA as the put result (correct) |
| `star-a5.c:1294` | `a5_inmux_put()` | `->put` | `v` | checked | checked `< 0`; a positive result (changed) is collected and returned to ALSA as the put result (correct) |
| `star-a5.c:2265` | `star_a5_shutdown()` | `snd_soc_component_update_bits` | `MADERA_OUTPUT_ENABLES_1` | ignored | ignored on purpose: best-effort outputs off at shutdown; the A3 shutdown cuts the rail after |
| `abox-a5.c:665` | `a5_sif_format_ipc()` | `regmap_update_bits` | `ABOX_SPUS_CTRL1` | ignored | ignored on purpose: the SPUS/SPUM format field (cached ABOX regmap); the config IPC sent right after carries the same format and its error is returned |
| `abox-a5.c:669` | `a5_sif_format_ipc()` | `regmap_update_bits` | `ABOX_SPUM_CTRL1` | ignored | ignored on purpose: the SPUS/SPUM format field (cached ABOX regmap); the config IPC sent right after carries the same format and its error is returned |
| `abox-a5.c:1052` | `a5_uaif_spk_put()` | `snd_soc_dapm_put_enum_double` | `u` | returned | returned to ALSA (DAPM enum put, 1 = changed) |
| `abox-a5.c:1171` | `a5_flush_ev()` | `snd_soc_component_update_bits` | `reg` | returned (compared < 0) | tested `< 0` (update_bits returns 1 on a change): correct |
| `abox-a5.c:2810` | `a5_sifs_hw_params()` | `regmap_update_bits` | `ABOX_SPUS_CTRL_SIFS_CNT0` | returned | returned to ASoC (regmap: 0/-errno) |
| `abox-a5.c:2813` | `a5_sifs_hw_params()` | `regmap_update_bits` | `ABOX_SPUS_CTRL_SIFS_CNT0` | returned | returned to ASoC (regmap: 0/-errno) |
| `abox-a5.c:2816` | `a5_sifs_hw_params()` | `regmap_update_bits` | `ABOX_SPUS_CTRL_SIFS_CNT1` | returned | returned to ASoC (regmap: 0/-errno) |
| `abox-a5.c:2830` | `a5_sifs_hw_free()` | `regmap_update_bits` | `ABOX_SPUS_CTRL_SIFS_CNT0` | returned | returned to ASoC (regmap: 0/-errno) |
| `abox-a5.c:2832` | `a5_sifs_hw_free()` | `regmap_update_bits` | `ABOX_SPUS_CTRL_SIFS_CNT0` | returned | returned to ASoC (regmap: 0/-errno) |
| `abox-a5.c:2834` | `a5_sifs_hw_free()` | `regmap_update_bits` | `ABOX_SPUS_CTRL_SIFS_CNT1` | returned | returned to ASoC (regmap: 0/-errno) |
| `abox-a5.c:2966` | `a5_uaif_startup()` | `regmap_update_bits` | `ABOX_UAIF_CTRL0(n` | checked | checked (0/-errno) |
| `abox-a5.c:2981` | `a5_uaif_shutdown()` | `regmap_update_bits` | `ABOX_UAIF_CTRL0(n` | ignored | ignored on purpose: SPK enable off at shutdown, best effort (4.9: a paused stream gets no STOP) |
| `abox-a5.c:3045` | `a5_uaif_set_fmt()` | `regmap_update_bits` | `ABOX_UAIF_CTRL0(n` | ignored | UAIF_MODE ignored on purpose (same register block and svc path as the CTRL1 write whose error is returned) |
| `abox-a5.c:3046` | `a5_uaif_set_fmt()` | `regmap_update_bits` | `ABOX_UAIF_CTRL1(n` | returned | UAIF_MODE ignored on purpose (same register block and svc path as the CTRL1 write whose error is returned) |
| `abox-a5.c:3101` | `a5_uaif_hw_params()` | `regmap_update_bits` | `ABOX_UAIF_CTRL1(n` | returned | returned to ASoC (regmap: 0/-errno) |
| `abox-a5.c:3128` | `a5_uaif_trigger()` | `regmap_update_bits` | `ABOX_UAIF_CTRL0(n` | returned | returned to ASoC (regmap: 0/-errno) |
| `abox-a5.c:3134` | `a5_uaif_trigger()` | `regmap_update_bits` | `ABOX_UAIF_CTRL0(n` | returned | returned to ASoC (regmap: 0/-errno) |
| `abox-a5.c:3170` | `crownlte_abox_a5_uaif_tristate()` | `regmap_update_bits` | `ABOX_QCHANNEL_DISABLE` | returned | returned (regmap: 0/-errno) |
| `madera.c:708` | `madera_inmux_put()` | `regmap_update_bits_check` | `e->reg` | checked | checked `< 0` (the mainline mux field; A6 r2 removed the IN_MODE write) |
| `madera.c:1216` | `madera_configure_input_mode()` | `regmap_update_bits` | `MADERA_IN1L_CONTROL + (i * 8` | ignored | ignored (mainline style, kept): probe-time input mode bits; a failure only leaves an input mode wrong, no output or volume |
| `madera.c:1226` | `madera_configure_input_mode()` | `regmap_update_bits` | `MADERA_ADC_DIGITAL_VOLUME_1L + (i * 8` | ignored | ignored (mainline style, kept): probe-time input mode bits; a failure only leaves an input mode wrong, no output or volume |
| `madera.c:1230` | `madera_configure_input_mode()` | `regmap_update_bits` | `MADERA_ADC_DIGITAL_VOLUME_1R + (i * 8` | ignored | ignored (mainline style, kept): probe-time input mode bits; a failure only leaves an input mode wrong, no output or volume |
| `madera.c:2331` | `madera_in_ev()` | `snd_soc_component_update_bits` | `reg` | ignored | ignored (mainline style, kept): input mute bits in a DAPM event |
| `madera.c:2341` | `madera_in_ev()` | `snd_soc_component_update_bits` | `reg` | ignored | ignored (mainline style, kept): input mute bits in a DAPM event |

## 12. Hardware run 2: the output gate was looked up before it existed (r2)

```
22.021 audio A5: HPOUT2 Digital Volume: boot value above the cap, clipped to 48
22.021 audio A5: control "HPOUT1L Input 1" not found: cap/gate missing
22.021 audio A5: card registration: volume limit: fail closed: ...
22.022 audio A5: codec power cut confirmed (LDO34 off, rail closed): ...
22.022 ASoC: error at snd_soc_card_late_probe on Star-Madera: -2
```

### 12.1 Cause

The name is right: cs47l92.c:391 `MADERA_MIXER_CONTROLS("HPOUT1L", ...)` and
`MADERA_MIXER_WIDGETS(OUT1L, "HPOUT1L")` give "HPOUT1L Input 1..4 Volume" (component controls) and
the DAPM mux widgets "HPOUT1L Input 1..4". A mux widget's kcontrol takes the widget's name (6.12
`dapm_create_or_share_kcontrol()`), but it is only created by `snd_soc_dapm_new_widgets()`, which
`snd_soc_bind_card()` calls **after** late_probe (soc-core.c: `snd_soc_card_late_probe()`, then
`snd_soc_dapm_new_widgets()`). The 9 capped volumes are component controls and passed; the 24
output-gate entries are DAPM kcontrols and could not exist yet. A5 never reached them (it stopped at
the first limit), and the A5 self-test checks names at ~90 s, when they exist.

HPOUT1 needs the gate: on crownlte nothing uses HPOUT1 (the 4.9 card has no route to it), so any
source on its mixers is refused and counted, like HPOUT3 (the 4.9 receiver) and SPKDAT1.

### 12.2 Fix

`star-a5.c`: each `a5_wraps[]` entry says whether it is a DAPM kcontrol (`.dapm`, the gate entries).
late_probe: (1) the capped volumes (component controls): limit, read-back, cache and hardware checks;
(2) `snd_soc_dapm_new_widgets()` itself (ASoC's later call finds them created; its power pass runs
with every cap verified, nothing streams); (3) the gate wrappers on the mux kcontrols; (4) the cache
and hardware checks again. All before `snd_card_register()`. A missing name still fails closed.

### 12.3 The names, generated from the source

`tools/testing/crownlte/a6-names-check.py` reads the arrays the drivers register
(`cs47l92_snd_controls[]`, `cs47l92_dapm_widgets[]`, `cs47l92_dai[]`, `cs47l92_dapm_routes[]`, and
star-a5's / abox-a5's arrays), expands every madera/wm_adsp/local macro from its `#define`, and
names controls the 6.12 way (mux kcontrol = widget name, mixer kcontrol = "<widget> <control>",
`ABOX ` prefix for the ABOX component). It checks every name the card looks up, with the phase:

| Check | What | Result (r2) |
|---|---|---|
| W1 | capped volumes are cs47l92 component controls, not marked .dapm | 9, ok |
| W2 | gate entries are cs47l92 mux kcontrols, marked .dapm | 24, ok |
| R | card routes (30) and ABOX routes (202): every widget exists | ok |
| P | card pin switches name card widgets | 5, ok |
| C | self-test capture paths: every widget exists, every hop is a route | 45 widgets, 35 hops, ok |
| A | the 4.9 input mux aliases: targets are cs47l92 DAPM mux kcontrols | 4, ok |
| E | extcon-madera's forced pins (MICBIAS1, MICBIAS2, MICVDD) | ok |
| H | the 141 HAL control names: unresolved = exactly the 5 a5_amp_ctls | ok |

Tables: cs47l92 391 controls, 475 widgets (247 DAPM kcontrols), 14 DAI streams; ABOX 63 controls,
89 widgets (51 DAPM kcontrols), 31 streams; 22 firmware placeholders. `--mutations` applies 8
known-bad edits (the gate without `.dapm` = this hardware failure, a wrong capped name, a wrong
gate name, the old capture names, a capture hop that is no route, a wrong alias target, a wrong
HAL name, a route to a missing widget): 8 of 8 caught.

### 12.4 Two more bugs the check found

- **Self-test capture paths** (A5b) named "IN1L PGA", "IN3L PGA", ... : mainline cs47l92 calls the
  input PGAs "IN1L" ... "IN4L"; the self-test would have printed `capture_paths=0/5` and FAILed. Now
  the real chains, source to sink, with the micbias: e.g. headset mic MICBIAS2A: HEADSETMIC ->
  IN1BLN -> IN1L Analog Mux -> IN1L Mode -> IN1L -> AIF1TX1 Input 1 -> AIF1TX1 Mixer -> AIF1TX1 ->
  AIF1 Capture -> ABOX UAIF0 Capture.
- **The 4.9 input mux names the HAL sets** ("IN1L Mux", "IN2L Mux", "IN2R Mux" in mixer_paths)
  do not exist in mainline (`madera_inmux[]` templates are named so, but a mux kcontrol takes its
  widget's name: "IN1L Analog Mux"). The HAL's headset/sub-mic input selection would have failed.
  r2 adds the four 4.9 names as card controls (`a5_inmux_aliases[]`, after the widgets exist): A/B
  goes to "INnX Analog Mux", and for the left channel the mode control (r3: "INn Mode") becomes
  Digital on A when that
  side is a digital mic (cirrus,inmode 2), Analog otherwise (4.9 `madera_inmux_put()` on
  CS47L92/93), both through the DAPM controls' own put(), so DAPM routing and the micbias it powers
  follow.

### 12.5 Model

`a6-cap-model.py` (r2): a gate control (DAPM kcontrol, limit 0) besides the two volumes, the
lookup phase (a DAPM kcontrol exists only after the widgets), and a "missing name" fault on every
control. A6r2 + dynamic minors: 11520 cases, 0 failures; every missing name fails closed (2160 of
2160). Evidence it keeps reproducing: A6r1 fails closed at the gate lookup in all 720 fault-free
boots (this hardware run), A5 + static minors refuses all 720, A5 + dynamic minors registers 612
above-cap boots with the cap stage skipped, A6r2 without the hardware check registers 1008
ignored-write cases above the cap, A6r2 + static minors refuses all 720.

## 13. Shared DAPM controls: the mode controls (r3, Sol A6 R3)

### 13.1 How 6.12 names a DAPM widget's control

`dapm_create_or_share_kcontrol()` (sound/soc/soc-dapm.c): a widget's i-th control template is
`&w->kcontrol_news[i]`. `dapm_is_shared_kcontrol()` looks for another widget of the **same DAPM
context** whose `kcontrol_news[j]` is the **same pointer**; if there is one, the control is shared,
named after the template's `.name`, created once, and every widget using it is on its list. Unshared:
a mux/demux control takes the widget name; a mixer, switch, PGA, effect or out_drv control is
"<widget> <template name>"; a mixer_named_ctl takes the template name; `no_wname_in_kcontrol_name`
drops the widget name. `snd_soc_cnew()` adds the component prefix.

In cs47l92 the mode muxes "IN1L Mode"/"IN1R Mode" both use `&madera_inmode[0]` and "IN2L
Mode"/"IN2R Mode" `&madera_inmode[1]` (madera.c: `SOC_DAPM_ENUM("IN1 Mode", ...)`, `("IN2 Mode",
...)`): the controls are **"IN1 Mode"** and **"IN2 Mode"**. The checker now derives this from the
source; the only other template-named DAPM controls in cs47l92 are "DRC1/DRC2 Activity Output
Switch" (switch widgets: widget + template).

### 13.2 One mode for the pair: matches the hardware, 4.9 and the HAL paths

The mode is the IN_MODE bit of INnL_CONTROL: one bit for the input pair (L and R), so one shared
control is what the hardware has. 4.9 `madera_inmux_put()` on CS47L92/93 wrote it from the left
mux only ("IN1L Mux": dmode = inmode[0][0]; "IN1R Mux": dmode 0, no write; same for IN2), which
the aliases reproduce: "IN1L/IN2L Mux" set the pair's mode, "IN1R/IN2R Mux" only their source.
The crownlte DT `cirrus,inmode = <2 2 0 0 2 2 1 1>`: IN1A L/R and IN2A L/R digital, IN1B
differential, IN2B single-ended.

| HAL path (4.9 mixer_paths + card routes) | Input | Mode set | Effect on the other channel of the pair |
|---|---|---|---|
| headset mic | IN1L, mux B (IN1BLN/P) | "IN1 Mode" Analog | IN1R also analogue: no HAL path uses IN1R (no card route to IN1A/IN1R) |
| main mic (DMIC1) | IN3L (a DMIC-only input, no mode mux) | none | none |
| sub mic (DMIC2) | IN2L, mux A (IN2ALN) | "IN2 Mode" Digital | IN2R digital: the IN2A digital pair, as 4.9 |
| DMIC3 / DMIC4 | IN3R / IN4L (DMIC-only) | none | none |
| FM | IN2L/IN2R, mux B (IN2BL/BR) | "IN2 Mode" Analog (from "IN2L Mux") | both analogue, as 4.9; FM and the sub mic cannot run together on the IN2 pair, in 4.9 neither |

Headset mic and sub mic are on different pairs (IN1 and IN2), so they do not disturb each other.
Writing only "IN2R Mux" B while "IN2 Mode" is Digital leaves the mode Digital, exactly as 4.9.

### 13.3 Ground truth from the next hardware run

The A5 self-test now prints every kcontrol name the card has (`audio selftest A5: kcontrols: a |
b | ...`, about 220 characters per line, then `N total`). `a6-names-check.py <tree> --kcontrols
<log>` compares them with the names it computes (component, card, alias, DAPM, ABOX and firmware
placeholder controls) and lists both differences (runtime-only controls such as wm_adsp firmware
controls or firmware components outside the static table are expected extras).
