# crownlte 6.12: audio stage A5b, jack detection, capture, earlier card

Branch `crownlte-audio-a5b` from `crownlte-audio-a5` f4de96c89 (A4b/A5 r4,
Sol R5 APPROVED). **Build only; not run on the phone.** Sol R1 on
5c738aafd: CHANGES (2 should, 2 nits) + the owner's firmware-control item,
fixed in fix round 1 (section 12); Sol R2 on 3d0158e0b: 1 item left,
fixed in fix round 2; Sol R3 on cae95cac1: APPROVED with one nit, fixed in
fix round 3. **Current pack: `rom-ram/pack-romram-audio-a5b-r3`.** Same owner rules as
A5 (`audio-a5.md`): the MAX98512 amps stay unbound and untouched until A6;
no speaker or earpiece path; nothing audible except the headset at the
A4a level (HPOUT2 cap -40 dB); `/efs` never written; no PMIC write except
the LDO34 enable bits through the A3 policy; PLL_AUD never written.

| Item (owner's list) | Result |
|---|---|
| 1. Jack detection | **done**: 4.9 extcon-madera (extcon cables + input switch/key events), HP impedance step, mic detect, `/sys/class/audio/earjack`, inside the A5 quarantine and under the cap (sections 2, 3) |
| 2. MICBIAS / capture | **done**: the 4.9 MICBIAS1/2 and MICVDD values, the 4.9 headset-mic mute handshake, capture paths listed by the self-test; amps/speaker still refused (section 4) |
| 3. abox sysfs/debug for the HAL | **not done**, findings in section 9 (debug dumps only, nothing the HAL needs to run) |
| 4. Earlier card | **done**: card at the A3 PASS (~21 s instead of ~116 s), ABOX register cache + config replay until the service runs (section 5) |
| 5. Suspend while the firmware runs | **not done**, design and blockers in section 9 |
| 6. Self-test and this document | **done** (sections 6, 8) |

## 1. Commits

See `git log f4de96c89..crownlte-audio-a5b` (listed with the artifacts in
section 11).

## 2. Jack detection: what 4.9 did and what the HAL consumes

The running 4.9 kernel (`/root/crownlte-hid-kernel`, `.config`):
`CONFIG_EXTCON_MADERA=y`, `CONFIG_EXTCON_MADERA_INPUT_EVENT=y`,
`CONFIG_SWITCH_MADERA` not set. So 4.9 reported a jack through:

- an **extcon device** with the cables `EXTCON_JACK_HEADPHONE`,
  `EXTCON_JACK_MICROPHONE` (Android `WiredAccessoryManager` finds extcon
  devices by cable name, `/sys/class/extcon/extconN/cable.M/name`);
- an **input device** "madera-extcon" with `SW_HEADPHONE_INSERT`,
  `SW_MICROPHONE_INSERT`, `SW_JACK_PHYSICAL_INSERT` (used when
  `config_useDevInputEventForAudioJack` is set) and the button keys of
  `cirrus,micd-ranges`: KEY_MEDIA, KEY_VOICECOMMAND, KEY_VOLUMEUP,
  KEY_VOLUMEDOWN, KEY_SEARCH;
- `/sys/class/audio/earjack/{state,key_state,mic_adc,select_jack}`
  (`sec_audio_sysfs.c` + `jack_madera_sysfs_cb.c`). The vendor HAL
  (`audio.primary.universal9810.so`, `libaudioproxy.so`, strings checked)
  does not read it; Samsung framework services did.

No `switch` class (h2w) existed in 4.9, so none is added.

**Port** (`drivers/extcon/extcon-madera.c`, `include/linux/extcon/
extcon-madera*.h`, `include/dt-bindings/extcon/extcon-madera.h`): the 4.9
driver, adapted to 6.12 (wakeup source API, `devm_fwnode_gpiod_get`,
fallthrough, void remove, local EDRE defines, inline notifier call) and to
mainline madera:

- **Clamp semantics.** Mainline `madera_hp_ev()`/`madera_core_init()` use
  `out_clamp[n] = true` for "output allowed", indexed by output - 1; 4.9
  used true = clamped, index 0. The port writes
  `out_clamp[output - 1] = !clamp` and `out_shorted[output - 1]`, so the
  DAPM output event keeps HPOUT2 off while the jack clamp is set.
- **Probe only once the card is instantiated** (4.9 waited for
  `dapm->card` only, which mainline sets at the codec component probe,
  mid-bind). The device is the madera MFD cell created at boot (mainline
  `cs47l92_devs[]`, MICVDD as parent supply); its probe defers until then,
  and star-a5 calls `device_attach()` right after the card registered.
- **Quarantine.** `madera_extcon_quarantine()` (called first in star-a5
  `a5_quarantine_codec()` and at shutdown) sets `madera->accdet_off` (a
  later probe returns -ENODEV) and `info->quarantined` (the HPDET, MICDET
  and jack-detect IRQ handlers, which also run the moisture check, the
  MICD work and the state timeout work return before any access), and cancels the two delayed works
  without waiting (they take the DAPM lock the caller may hold; a work
  already past its check only reaches the cache-only regmaps).
- **HPOUT2 re-enable after the clamp.** extcon-madera restores the HPOUT2
  enable bits from `madera->hp_ena` outside DAPM when a jack is measured.
  It now first calls `madera->out_restore_check`, set by the card to
  `a5_enforce()` (the same cap check as the guard supplies, under the DAPM
  lock; a failure cuts the codec). It only restores HPOUT2: the mask is
  OUT(output) and `cirrus,accdet/acc@2` has reg 2; a bigger output index
  is refused at probe.
- **Manual mic measurement** (`mic_impedance` attribute of the extcon
  device, the 4.9 entry point; fix round 1): serialised, refused once
  detection is stopped, completion re-armed per request, the state
  timeout armed (4.9 never armed it), wait bounded at micd-timeout-ms +
  2 s; quarantine and removal wake waiters (-ENODEV). The card's
  `earjack/mic_adc` does not use it.
- **Remove / probe unwind** (fix round 1): stop flag, waiters woken,
  sysfs files removed, IRQs freed, both delayed works drained, then
  release.
- **Headset mic mute.** 4.9 `madera_in_ev()` does not unmute IN1L at
  power-up while extcon holds the headset mic muted (button press);
  mainline lacked this: added (`sound/soc/codecs/madera.c`).

**HP impedance** (4.9 `star_madera.c`): the HPDET notifier stores the 4.9
`imp_table` step (0-20 half-dB steps by impedance; the crownlte DT has no
`imp_table`, so the built-in table); "HPOUT2L/R Impedance Volume" writes
value + step as 4.9, but **never above the cap 0x30**: values above the cap
are still refused (-EINVAL), value + step above it is held at 0x30 and
counted (`imp_clamped` in the self-test). The step applies at the next
write, as 4.9.

**MICDET**: the notifier records the headset mic and its impedance
(`/sys/class/audio/earjack/state` and `mic_adc`).

**earjack sysfs** (`/sys/class/audio/earjack`): `state` = headphone or
mic present (4.9 `get_jack_status`); `key_state` = 1 while the MICD level
is the KEY_MEDIA range (4.9 `get_key_status`: one read of
MIC_DETECT_1_CONTROL_3, skipped once the card is blocked); `mic_adc` = the
last MICDET impedance in ohms (**differs from 4.9**, which started a manual
mic measurement on every read: no codec write from a sysfs read here);
`select_jack` = accepted and ignored (4.9: "To be developed"). Modes 0444 /
0200 (4.9 had 0664 everywhere; 6.12 warns on writable attributes without a
store).

## 3. Accessory-detect DT (`exynos9810-crownlte-romram-audio-a5b.dtsi`)

From the 4.9 DT (`exynos9810-crownlte_eur_open_26.dts` 7515, 7550-7612):
`cirrus,gpsw = <3 0>`; `cirrus,accdet { acc@2 { reg = <2>; ... } }` with
every 4.9 property (micd-bias-start-time 1, micd-rate 7, detect debounce
300 ms, clamp mode 8, JD2, hs-mic IN1, init delay 30 ms, micd-dbtime 1,
timeout 1000 ms, force-micbias, short-circuit 2 ohm, ext-res 3300, the
button ranges, software compare, open-circuit declare, jd-wake-time 5 s,
moisture pin 7 / 2000 ohm / debounce 100, micd-configs `<0 1 4 0 1>`,
hpd-pins `<2 5 0 0>`). 4.9 named the node `acc@1` with reg 2; renamed to
its reg (the driver reads reg only; dtc would warn otherwise). `micvdd`
3.0 V.

## 4. MICBIAS and capture (item 2)

4.9 `madera_configure_micbias()` with the crownlte DT. Mainline madera has
no micbias regulators (MICBIASx are DAPM supplies), so the card writes the
4.9 values once at registration (`a5_micbias[]`, `a5_late_probe()`), after
checking MICBIAS1/2 are not enabled, each read back:

| Register | Mask | Value | Meaning (4.9 DT) |
|---|---|---|---|
| 0x218 MIC_BIAS_CTRL_1 | 0x81ea | 0x0060 | MICBIAS1 1.8 V (DMICs), no bypass, no ext cap, no soft start (default 0x00e6: 2.2 V, bypass) |
| 0x219 MIC_BIAS_CTRL_2 | 0x81ea | 0x01a8 | MICBIAS2 2.8 V (headset mic), soft start (default 0x00e6) |
| 0x21c MIC_BIAS_CTRL_5 | 0x0222 | 0x0222 | active discharge 1A/1B/1C (= reset default) |
| 0x21e MIC_BIAS_CTRL_6 | 0x0002 | 0x0002 | active discharge 2A (= reset default) |

"cirrus,ext-cap" is in the DT, but 4.9 read "wlf,ext-cap": ext cap 0 in
4.9, kept. MICVDD (LDO2, register 0x213 VSEL) 3.0 V via the `micvdd`
node (default 2.5 V); the regulator core sets it when the micsupp
regulator registers at the madera probe. A failure is not a safety item:
the self-test fails with `micbias`.

Capture paths (4.9 card routes, unchanged from A5) are listed by the
self-test, card source to the UAIF0 capture DAI: headset mic (HEADSETMIC
- MICBIAS2A - IN1BLN - IN1L PGA - AIF1TX1), main mic DMIC1 (MICBIAS1A -
IN3L), DMIC2 (MICBIAS1B - IN2ALN - IN2L PGA - AIF1TX2), DMIC3 (MICBIAS1C -
IN3R), DMIC4 (MICBIAS1B - IN4L). Capture goes UAIF0 -> ABOX NSRC -> WDMA;
nothing in it reaches UAIF1/amps (UAIF1 start still refused and counted).

## 5. Earlier card (item 4) and the boot timeline

Why audioserver crash-looped until ~116 s in A5: the card registered only
after the A3 PASS (A3 self-test at 115 s) **and** with the A2 service
running (~75 s). Both gates were set late on purpose for the first trials.

A5b:
- **A3 self-test 115 s -> 20 s** (the A3 minimum, `A3_START_MIN_MS`);
  it needs only the A2 gate armed (probe), not the A2 self-test.
- **A2 self-test 60 s -> 25 s** (after A3, so the two trials do not
  overlap); the firmware request still waits for ueventd (user-helper
  fallback, 60 s loading timeout: the files must be readable by ~85 s
  instead of ~120 s).
- **The card registers at the A3 PASS, with the service pending or
  running** (`a5_register()`). The ABOX side does what 4.9 does around a
  firmware boot: the regmap has the 4.9 cache (`abox_reg_defaults_9810`,
  volatile/readable lists; writeable limited to what the driver writes);
  until the service runs it is cache-only, config IPCs (SIF rates/formats,
  ERAP, audio mode, sound type) and VOL_FACTOR3 are only recorded. The A2
  service calls a new `started` client callback when it goes RUNNING;
  `a5_start_work()` then syncs the cache (only values that differ from the
  4.9 defaults, `regcache_mark_dirty()` + `regcache_sync()`, as 4.9
  `abox_restore_register()`) and replays the config (4.9
  `abox_restore_data()`; VI sense forced 0). The service counts as up
  (`svc_up`) only after the sync **and** every replayed IPC succeeded
  (fix round 1); PCM and UAIF opens are refused (-ENODEV) until then. A
  failure (an IPC not acked while the firmware settles is the transient
  case) puts the regmap back to cache-only and retries the whole sync +
  replay 1 s later, at most 3 attempts; after the third the opens stay
  refused for the boot and the self-test fails `abox-sync`.
- **A5 self-test 150 s -> 90 s.**

| Time (expected) | Event |
|---|---|
| ~2-5 s | madera probe (A3 policy), MICVDD 3.0 V, extcon-madera probe defers |
| ~5-15 s | Android init, ueventd; audioserver may start and restart until the card exists |
| 20 s | A3 codec self-test (~1 s) |
| ~21 s | card "Star-Madera" registered: /dev/snd, 25 PCM devices, all driver controls (ABOX ones cached), MICBIAS config, extcon-madera bound (jack state reported) |
| 25 s | A2 self-test (firmware boots), then the service boot |
| ~40 s | service RUNNING: cache synced, config replayed, PCM opens allowed; the firmware reports its components: "ERAP info ...", "OEM ...", "Speech ...", "PCM ext ..." controls appear |
| 90 s | `audio selftest A5` |

**Firmware component controls from card registration (fix round 1).**
A HAL that opens the mixer before the service runs would not see controls
added later (tinyalsa enumerates at `mixer_open`). The firmware components
the mixer_paths uses ("ERAP info", "OEM", "Speech", "PCM ext") are
therefore registered at card registration as placeholders, from a static
table taken from the shipped firmware: vendor `calliope_dram.bin` (sha256
2c26b1c4...) holds the ABOX_COMPONENT_DESCRIPTIOR structures at 0x17c770
(ERAP info, id 9: DSM On, Bypass On, Mute Primary, FM Radio On, USB On,
A2DP Offload On (0..1), A2DP PARAM (9 values 0..255), A2DP DYN PARAM),
0x17eff0 (OEM, id 1: NXP Mode 0..4, AP Call type 0..85, AP Call BW
0..INT_MAX, Bargein type 0..12, Energyinfo 0..INT_MAX, Conference 0..2, REF
LCH MUTE 0..2), 0x17f170 (Speech, id 0xd5d5: DHA data 14 x 0..255, Param,
Volume, Antishock, Update Flag 0..255) and 0x17c5c4 (PCM ext, id 7:
APCALL BUFFTYPE, VPCMIN ON 0..1). 4.9 itself had no static list (it added
what the firmware reported), so names, ids, counts and ranges come from
the firmware image, which is the source 4.9 read at run time; nothing had
to be guessed. Behaviour:
- before the firmware reported the component and the service is up:
  writes are range-checked and gated exactly as the reported controls
  ("ERAP info DSM On"/"Bypass On" only 0, counted), stored and marked
  pending; reads return the last written value, or the minimum (0) before
  any write (the firmware does not publish defaults);
- when the firmware reports the component and its descriptor equals the
  table (id, every control id/count/min/max), the placeholders become the
  real controls (no re-add); pending values are sent then (or by
  start_work before the service counts as up); a failed send stays
  pending, is counted and is sent again at the next write; after that
  reads ask the firmware as before;
- if a report differs from the table, its placeholders are removed and
  the reported controls added late (logged); a firmware component not in
  the table is added late as in A5.
Unchanged gates: VI Sensing, UAIF1/UAIF4 SPK, DSM On / Bypass On.
PCM opens before the service is up still fail (-ENODEV); the HAL retries
at the next stream.

## 6. Every new hardware write, and its guard

| When | Write | Guard |
|---|---|---|
| boot, madera probe | MICVDD LDO2 VSEL 0x213 -> 3.0 V (micsupp regulator registration; LDO still off) | codec register only; no output |
| ~21 s, card registration | MIC_BIAS_CTRL_1/2 level/bypass/rate (table above); CTRL_5/6 discharge bits (no change from reset) | MICBIAS1/2 must be disabled; read back; after the cap is verified |
| ~21 s, extcon-madera probe | MICD/HPDET/accessory-detect config (MIC_DETECT_1_CONTROL_0/1/2, MIC_DETECT_1_LEVEL_1-4, ACCESSORY_DETECT_MODE_1, HEADPHONE_DETECT_0/1, JACK_DETECT_ANALOGUE, MICD_CLAMP_CONTROL, INTERRUPT_DEBOUNCE_7, IRQ1_MASK_6/STATUS_6, GP_SWITCH_1, OUTPUT_PATH_CONFIG_2 HP2 ground select, the cs47l92 HP tuning patch 0x460-0x47e) | card instantiated and not blocked; refused after a quarantine; none of these is a volume or an enable other than below |
| jack events | HPOUT2 clamp (HEADPHONE_DETECT_0 HPD_OVD), OUTPUT_ENABLES_1 OUT2L/R off at clamp, **OUT2L/R restored from hp_ena at unclamp**, MICBIAS2A/MICVDD via DAPM pins during detection, IN1L mute bit (button) | restore only after `a5_enforce()` passed (cap verified, else codec cut); only OUT2 bits; nothing when quarantined |
| ~40 s, service RUNNING | ABOX SFRs that differ from the 4.9 reset defaults (ROUTE, SPUS/SPUM, SIFS CNT, UAIF0-4 CTRL0/1, DSIF, Q-channel), the recorded config IPCs, VOL_FACTOR3, pending firmware-control values (UPDATE_COMPONENT_CONTROL); up to 3 attempts | writeable list excludes SYSPOWER, remap, SYSTEM_CONFIG0, DYN_CLOCK_OFF; A2 SFR allow-list; UAIF1/UAIF4/DSM/VI gates act at control put time, before caching |
| shutdown | no output restore from now on, extcon quarantine + drain (IRQ thread, both works, manual readers, outside the DAPM lock), then the A5 output-off write | fix round 1 |

Unchanged: amps unbound (no node, no driver); PLL_AUD never written;
`/efs` never written; PMIC only LDO34 through A3. Not written by
extcon-madera: DAC volumes 0x419/0x41D, mixer volumes, OUT1/OUT3/SPK.

## 7. Files

- `drivers/extcon/extcon-madera.c`, `drivers/extcon/Kconfig` (EXTCON_MADERA,
  EXTCON_MADERA_INPUT_EVENT), `drivers/extcon/Makefile`,
  `include/linux/extcon/extcon-madera.h`, `extcon-madera-pdata.h`,
  `include/dt-bindings/extcon/extcon-madera.h`
- `include/linux/mfd/madera/core.h`, `pdata.h`: the 4.9 fields extcon
  uses (accdet pdata, hp_impedance_x100, extcon_info, hs_mic_muted,
  moisture_detected) + `accdet_off`, `out_restore_check`
- `sound/soc/codecs/madera.c`: hs_mic_muted in `madera_in_ev()`
- `drivers/soc/samsung/exynos9810-abox-a2.c`, `include/soc/samsung/
  exynos9810-abox-a2.h`: `abox_svc_client.started`
- `sound/soc/samsung/crownlte/abox-a5.c`, `crownlte-a5.h`: register cache,
  config replay, `crownlte_abox_a5_svc_up()`
- `sound/soc/samsung/crownlte/star-a5.c`: registration at the A3 PASS,
  notifier, impedance step, MICBIAS, earjack, extcon attach, quarantine,
  self-test
- DTS `exynos9810-crownlte-romram-audio-a5b.dtsi`,
  `exynos9810-crownlte-romram-v23a-int7-audio-a5b.dts`; config
  `arch/arm64/configs/crownlte-audio-a5b.config` (= A5 +
  CONFIG_EXTCON, EXTCON_MADERA, EXTCON_MADERA_INPUT_EVENT; olddefconfig
  also lists the new EXTCON-dependent symbols as not set, e.g.
  CHARGER_BQ24190, SND_SOC_SAMSUNG_ARIES_WM8994)

## 8. Self-test A5 additions and test plan

New lines: `capture path <name>: <widgets>: ok|MISSING <widget>` (5
paths), `jack: accessory detection running|not-bound|quarantined,
headphone in|out (<ohms>, step <n>), headset mic present|absent (<ohms>),
MICBIAS config <err>`. The result line adds `capture_paths=5/5
accdet=running jack= mic= hp_ohms= imp_step= imp_clamped=`. New FAIL
reasons: `abox-sync`, `capture-paths`, `micbias`, `accdet`. Jack state is
read-only (last notifier values).

**Without a headset (anyone):**
1. `audio A5: card "Star-Madera" registered at ~21000 ms ... pending`,
   later `ABOX service running: register cache synced, config replayed (0
   IPC error(s))`; `audio selftest A5: PASS ... capture_paths=5/5
   accdet=running jack=out mic=no`.
2. `cat /sys/class/extcon/extcon*/name` lists madera-extcon (cables
   HEADPHONE, MICROPHONE...), `getevent -lp` lists the madera-extcon input
   device with SW_HEADPHONE_INSERT/SW_MICROPHONE_INSERT and the keys;
   `cat /sys/class/audio/earjack/state` = 0.
3. audioserver: restarts stop by ~21 s (`logcat -b all | grep -i
   audioserver`); `dumpsys media.audio_flinger` lists the primary module.
4. `tinymix "HPOUT2 Digital Volume"` <= 48; `speaker_routes_dropped` as A5.

**With the owner and a wired headset** (held away from the ears):
1. Insert: kernel `HPDET <ohms>`, `MICDET: headset mic present`;
   `getevent` SW_HEADPHONE_INSERT 1 (and SW_MICROPHONE_INSERT 1 for a
   4-pole); `earjack/state` 1; `dumpsys audio` shows
   AUDIO_DEVICE_OUT_WIRED_HEADSET; no `cap check failed`.
2. Play media from an app: audible at the capped level, never louder than
   the A4a tone; `tinymix "HPOUT2L Impedance Volume"` <= 48.
3. Buttons: play/pause (KEY_MEDIA), volume keys; `earjack/key_state` 1
   while play/pause is held.
4. Recorder app (headset mic) and with the headset out (main mic, DMIC1):
   the recording has signal; `tinycap` on pcm 9 as A4c.
5. Remove: SW_HEADPHONE_INSERT 0, route back to the (refused, silent)
   speaker.
6. A 3-pole headphone: no MICDET present; a short (<= 2 ohm) plug:
   HPOUT2 stays off (out_shorted).

## 9. Not done in A5b

**Item 3 (abox sysfs/debug).** `libaudioproxy.so` names
`/sys/devices/platform/17c50000.abox//0.abox_debug/` and
`/sys/kernel/debug/abox/` with `calliope_sram`, `calliope_dram`,
`calliope_iva`, `calliope_ramdump` (functions `proxy_fw_dump`,
`__calliope_dump`, "Calliope snapshot"): it copies them to
`/data/vendor/log/abox/` for a dump (dumpsys / crash), after an `access()`
check that only logs on failure. `/dev/snd/hwC0D%d` (hwdep) is used for
the MMAP-FD ioctl ("get MMAP FD IOCTL failed"), i.e. MMAP streams only.
Nothing on the HAL's start or stream path needs them, so
they were left for later: the dump files mean reading 4.9-sized DSP
memory windows through the A2 svc `fw_read` (read-only) behind a
debug-only device. audio.primary also names `/proc/device-tree/sound/
mixer-paths`; this DT has no such property, as in A5 (not changed).

**Item 5 (system suspend with the firmware running).** Not implemented:
the A2 service keeps the DSP running for the boot and refuses suspend.
4.9 did it as: on idle (no stream, `abox_runtime_suspend()`), send the
system IPC ABOX_SUSPEND, wait for the firmware's idle, save the GIC and
SFR cache (`abox_save_register()`), CPU off, pd-aud off; on resume pd-aud
on, `abox_restore_register()`, firmware reload/restart and
`abox_restore_data()`, components restored. A5b already has the
restore half (register cache, config replay, `started` callback); what is
missing is the stop half in A2 (a controlled DSP stop and pd-aud off
outside the self-test, then a second service boot with the watchdog and
fault guards), runtime-PM of the ASoC device around streams, and the
codec rail (the card holds madera runtime PM for the boot). It cannot be
tested before 6.12 has a working suspend path (s2idle/deep sleep track),
and each service reboot is a new A2-class firmware boot that needs its own
review; left as the next step.

## 10. Risks

| # | Risk | Handling |
|---|---|---|
| B1 | extcon unclamp re-enables HPOUT2 outside DAPM | cap verified first (`out_restore_check` = `a5_enforce()`), else codec cut |
| B2 | the 4.9 clamp flag meaning is inverted in mainline | ported to mainline meaning; a wrong port would keep HPOUT2 off (silent), not louder |
| B3 | ABOX register cache vs firmware-written SFRs | 4.9 used the same cache and defaults; status registers volatile |
| B4 | firmware controls missing from a HAL started before ~40 s | placeholders from card registration (fix round 1); a firmware whose descriptors differ from the table gets its controls late again (logged) |
| B5 | A2 at 25 s before /vendor is readable | user-helper fallback waits 60 s; A2 FAILs cleanly (no audio this boot, card still registers, opens refused) |
| B6 | MICBIAS1 1.8 V lower than the 2.2 V reset level | the 4.9 value for the DMICs |
| B7 | impedance step raises the level | held at the cap 0x30, counted |
| B8 | moisture detection / jd-wake-time wake source | wakeup source registered; suspend still refused by A2 |

## 11. Build and artifacts

Commits on f4de96c89: a9b5d682f (extcon-madera port, madera core fields,
madera_in_ev), 7911ba138 (ASoC A5b: A2 `started`, ABOX cache/replay,
card), 1a6f56a72 (DTB + config), a6e76827f (this document), then this
artifacts update (documentation only).

Build: `make O=/mnt/ssd/a5b/out ARCH=arm64 LLVM=-18 -j3 Image dtbs`: OK,
no warning outside the vendor bcmdhd driver (as A5); W=1 on every changed
file (`drivers/extcon/extcon-madera.o`, `sound/soc/samsung/crownlte/`,
`sound/soc/codecs/madera.o`, `drivers/soc/samsung/exynos9810-abox-a2.o`):
0 warnings. A second `make Image` rebuilds nothing.

| Artifact | sha256 |
|---|---|
| Image | 96180c07de6238867777ba58f4dc9ac6fb6ae5e77b2ab4265484830a816fa9a4 |
| exynos9810-crownlte-romram-v23a-int7-audio-a5b.dtb | f8d01a18ebc19b7e269af58a1f797d775c8e4977c76121621527d144cc785357 |
| crownlte-audio-a5b.config | 1b66039824e74cf19048e5535bce03d5596be4fcb3431e5c28ab673153e8778f |
| ramdisk build-37 (unchanged) | 8c6bdaee810fbecc7455479e31ec96f6fba98970e4b1e9c9fc87f094f80b09a3 |
| `rom-ram/pack-romram-audio-a5b/recovery.img` (68149248 bytes, 0600) | b389f187278be2acca091d4d351e8208e958a7edc8ee9f6b9fd7b7bd809ed348 |

DTB semantic diff against A5: `/mnt/ssd/a5b/dtb/a5-to-a5b.semantic.diff`
(model string, the three self-test times, gpsw, accdet, micvdd; nothing
else). Copied with PROVENANCE.txt and manifest.json to the PC trial folder
`audio-a5b`, sha256 verified there. The recovery.img holds device data:
never publish.

## 12. Fix log

### Fix round 1 (Sol R1 on 5c738aafd: 2 should, 2 nits; + owner item)

| Item | Change |
|---|---|
| R1-S1 manual mic measurement | `extcon-madera.c` `madera_extcon_manual_mic_reading()`: `manual_lock` serialises, refused when stopped, `reinit_completion()` per request, `madera_jds_start_timeout()` armed, `wait_for_completion_timeout()` (micd-timeout-ms + 2 s), old state restored if the measurement is still current; quarantine/remove `complete_all()`, waiters return -ENODEV |
| R1-S2 readiness after replay | `abox-a5.c` `a5_start_work()` (delayed work): config IPCs sent with `replaying` (not `svc_up`); every error recorded in `sync_err`; `svc_up` published only after sync + replay + pending firmware-control values all succeeded (under ctl_mutex); on failure cache-only again, retried after 1 s, at most 3 attempts, then opens stay refused |
| R1-S3 remove/unwind | `extcon-madera.c` `madera_extcon_remove()` and the probe error path after the IRQs: `stopping` flag (all entry checks via `madera_extcon_stopped()`), readers woken, sysfs removed, IRQs freed, `madera_extcon_stop_works()` drains both works (twice: one may queue the other), then release; probe re-applies a quarantine that raced it |
| R1-S4 shutdown | `star-a5.c` `star_a5_shutdown()`: `shutting_down` (the restore check refuses), quarantine, new `madera_extcon_drain()` (synchronize_irq on the madera IRQ, both works, manual readers) outside the DAPM lock, then the output-off write; the unclamp path re-checks the stop flag under the DAPM lock |
| owner: early firmware controls | `abox-a5.c` `a5_fw_pre[]` placeholders from the shipped firmware descriptors, added at component probe, bound to the report or replaced (section 5) |

### Fix round 2 (Sol R2 on 3d0158e0b: R1-S2/S3/S4 resolved; R2-S1 left)

| Item | Change |
|---|---|
| R2-S1 manual read vs a newer state timeout | `extcon-madera.c` `madera_extcon_manual_mic_reading()`: any earlier deadline is cancelled (synchronously, before info->lock) and the manual state gets a fresh one with `mod_delayed_work()`; an expired reader, after its synchronous cancel, takes info->lock, restores the old state only if the measurement is still current, and re-arms the timeout of the state that is current then (`madera_jds_start_timeout()`), also the restored one; a refused start re-arms the deadline it cancelled |

Host-side check (`/mnt/ssd/a5b/r2_model.py`, not part of the kernel): every
interleaving of the reader, the detection IRQ thread (unplug / insert / mic
reading: cancel outside the lock, locked body ending in start_timeout) and
the shared timer, from IDLE and from an armed MIC state, up to two
detection events. R1 algorithm: 382 of 7300 end with a timeout state and
no timer (e.g. insert while an expired reader runs: MIC left without its
deadline). R2 algorithm: 0 of 15497. The model treats each step as atomic
and does not cover the codec side; it checks only the timer ownership.

### Fix round 3 (Sol R3 on cae95cac1: APPROVED; R3-S1 nit)

| Item | Change |
|---|---|
| R3-S1 a dequeued timeout callback times out a newer deadline | `extcon-madera.c`: `madera_jds_start_timeout()` (always called with info->lock held) records the current state's deadline in `info->timeout_deadline` (jiffies) and moves the timer to it (`mod_delayed_work()`); `madera_jds_timeout_work()`, once it holds info->lock, runs the state timeout only if that deadline has passed (`time_before()` on one jiffies sample), else re-arms for the remainder and returns. The manual read arms through `madera_jds_start_timeout()` as well |

Host-side check, extended (`/mnt/ssd/a5b/r3_model.py`): the callback is
two steps, "runs and blocks on info->lock" and its locked body, and a
synchronous cancel waits for a running callback. R2 code: 0 stalls, but
1148 of 31031 end states time the manual measurement out from an older
deadline (insert arms the timer, its callback is dequeued and blocked
while the manual read starts, then fires into it: the R3 case). R3 code:
0 stalls, 0 orphaned manual states, 0 early timeouts in 34267 end states.
Same limits as before (atomic locked steps, timer ownership only).
