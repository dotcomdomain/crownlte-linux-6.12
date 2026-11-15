# crownlte 6.12: audio stage A6, the Star-Madera card on hardware

Branch `crownlte-audio-a6` from integration-13 r1 d25685abe. **Build only; not run on the phone.**
Input: the first hardware run of the A5/A5b card, trial eff2-r2 (int13 + eff2) on 2026-11-15,
logs on gekko in `/mnt/ssd/trials/eff2-r2-hw1/` (private: device data, never publish).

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
the second (ALSA minors). Either one alone keeps the card from registering.

## 2. Bug 1: the HPOUT2 cap treated "changed" as a failure

`a5_wrap_controls()` calls `snd_soc_limit_volume(card, name, max)` for every capped volume (HPOUT2
Digital Volume and the 8 HPOUT2L/R Input 1-4 volumes: 9 controls). In this 6.12 that returns
`snd_soc_clip_to_platform_max()`, which reads the control, clips each channel to `platform_max` and
returns the control's `put()`. `snd_soc_put_volsw()` returns **1 when it changed a register**. The
CS47L93 reset value of DAC_DIGITAL_VOLUME_2L/2R is 0x80 (0 dB), above the cap 0x30 (-40 dB), so the
clip changed it, `put()` returned 1, and A5's `if (ret)` called it a failure: `limit 48 failed: 1`.

`a5_late_probe()` then returned 1. ASoC (`snd_soc_card_late_probe()`) only treats `< 0` as an
error, so the bind went on with the rest of late_probe skipped: no register check, no other
wrappers, no MICBIAS configuration, no jack notifier. The card still died afterwards in
`snd_card_register()` (section 3).

**Fix** (`sound/soc/samsung/crownlte/star-a5.c`):

- `a5_wrap_controls()`: only `ret < 0` from `snd_soc_limit_volume()` fails; `ret > 0` logs `boot
  value above the cap, clipped to N`.
- New `a5_limit_readback()`: right after the limit, the control is read back through its own
  `get()` (the codec registers via the regmap). Every channel must be within `[0, cap]`, else
  `-EIO` (a read error is passed on).
- Then, as before, `a5_check_codec(s, true, ...)` reads every capped register (DAC volumes
  0x419/0x41D, all HPOUT2 mixer input volumes, the gated mixer sources and output enables), brings
  any value down and reads it back.
- **A real failure fails closed**: an I/O error, a value still above the cap, or a capped control
  that is missing now goes through `a5_fail_closed()`. That mutes, quarantines the codec (extcon
  stopped, IRQ off, both regmaps cache-only, DSP work drained), cuts the LDO34 rail with the
  verified off, and blocks audio for the boot. The card is not registered. Before A6 a failed
  register check at registration only refused the card.
- `a5_card_remove()`: forgets the wrapped kcontrols (the card frees them), and after a fail-closed
  keeps the codec's runtime-PM hold, so no suspend callback runs on a quarantined codec.

**Audit** of every other place that tests a put / limit / update_bits result (the int13 audio
code: `star-a5.c`, `abox-a5.c`, `extcon-madera.c`, `exynos9810-abox-a2.c`,
`exynos9810-audio-a3.c`, `exynos9810-audio-a4a.c`):

| Site | Call | Verdict |
|---|---|---|
| `star-a5.c` `a5_wrap_controls()` | `snd_soc_limit_volume()` | **the bug**, fixed |
| `star-a5.c` `a5_wrap_put()` | `w->orig_put()` returned to ALSA | correct: a put returns 1 = changed |
| `star-a5.c` `a5_imp_vol_put()` | `snd_soc_component_update_bits()` returned to ALSA | correct (ALSA put semantics) |
| `star-a5.c` `a5_dre_put()` | `snd_soc_put_volsw()` returned to ALSA | correct |
| `star-a5.c` `a5_uaif0_shutdown()`, `star_a5_shutdown()` | `snd_soc_component_update_bits()` | result ignored (best-effort off) |
| `star-a5.c` `a5_cap_field()`, `a5_micbias_config()`, `a5_fail_closed()` | `regmap_update_bits()` | correct: 0 / -errno only (the "changed" flag is separate) |
| `abox-a5.c` `a5_flush_ev()` | `snd_soc_component_update_bits() < 0` | correct |
| `abox-a5.c` `a5_uaif_spk_put()`, UAIF SPK muxes | `snd_soc_dapm_put_enum_double()` returned to ALSA | correct |
| `extcon-madera.c` micbias pins | `snd_soc_dapm_force_enable_pin()/disable_pin()` | correct: 0 / -errno |
| `madera.c` `madera_inmux_put()` (A6 addition) | `regmap_update_bits_check() < 0` | correct |
| A2, A3, A4a | none of these calls | n/a |

No other `!= 0` test of a "changed" result exists in this code.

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
codecs keep the mainline behaviour):

- `madera_configure_input_mode()`: DMIC accepted on the A side; IN_MODE set to digital together
  with DMIC_SUP for IN1/IN2. The warnings are gone for this DT.
- `madera_inmux_put()`: for "IN1L Mux" / "IN2L Mux", IN_MODE follows the mux (A digital, B
  analogue), and a mode change counts as a change for the DAPM update.

New codec writes: IN1L_CONTROL / IN2L_CONTROL IN_MODE (bit 10) and DMIC_SUP, at the codec component
probe (card registration) and on those mux writes. Inputs only; no output, volume or PMIC write.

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

`tools/testing/crownlte/a6-cap-model.py` models the registration path against the 6.12 helpers:
`snd_soc_limit_volume()` -> `snd_soc_clip_to_platform_max()` (get, clip, put) and
`snd_soc_put_volsw()` returning 1 on a change. It runs the old and the new star-a5 logic for
"HPOUT2 Digital Volume" (stereo, cap 0x30) and a mixer input volume (mono, cap 0x20). Boot values
are below, at, just above, 0x80 and the maximum. Faults are injected one at a time: get error,
put error, read-back error, a register that ignores writes, and an I/O error in the register
check.

- Old logic: the card is refused in 29 of 29 fault-free boots with a value above the cap (the
  eff2-r2 failure) and registered in all others.
- New logic: 282 cases, 0 failures. With no fault the card registers with every channel at or
  below the cap. Every fault that leaves the cap unproven refuses the card and fails closed. The
  card never registers with a channel above the cap.

The int10 audio-pm model covers the suspend protocol, not registration, so this is a separate
model.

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
4. Sub mic: `tinymix "IN2L Mux" A`, record on the HAL's main/sub mic route, signal present;
   `tinymix "IN2L Mux" B` and back must not log errors.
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
