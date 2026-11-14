# crownlte 6.12: audio stages A4b/A5, ABOX ASoC and the Star-Madera card

Design: gekko `roadmap/audio-design.md` sections 1.5, 3.2, 3.3 (R5, R6),
4.3, 4.4, 5 "A4" (A4b, A4c) and "A5". Branch `crownlte-audio-a5` from
`crownlte-audio-a4` c15267c62 (A4a r1, Sol-approved, not run: needs a
headset). **Build only; not run on the phone.** Sol R1 on 6fbd208ca:
CHANGES (8 items), fixed in fix round 1; Sol R2 on 7a055f737: 6 resolved,
4 left, fixed in fix round 2; Sol R3 on e2c890074: 4 resolved, 3 left,
fixed in fix round 3; Sol R4 on a8762f33c: 4 resolved, 1 nit left, fixed in
fix round 4 (section 15), not re-reviewed yet.
**Current pack: `rom-ram/pack-romram-audio-a5-r4`** (section 12).

Owner decisions kept (G1-G5 "Yes to all", 2026-11-14, with the design's
rule): the MAX98512 amps stay **unbound and untouched** until A6 (G3/G4
come later, with DSM proven live); no speaker or earpiece path; nothing
audible except the headset at the A4a level; `/efs` never written; no PMIC
write except the approved LDO34 enable bits (G1, through the A3 policy).

What this stage delivers:

- **A4b (complete, built, packed):** the ABOX ASoC side of the 4.9 driver
  on top of the A2 firmware boot path, the 4.9 Star-Madera card with the
  exact 4.9 DAI-link / PCM order, the HPOUT2 volume cap on every HPOUT2
  volume, the speaker gate, the boot self-test `audio selftest A5`. The
  first ABOX -> headset playback (`tinyplay` on pcm 0) waits for the owner
  with a wired headset (section 10).
- **A5 (partly):** the ROM-RAM ramdisk the vendor HAL needs (build-37,
  `/efs/maxim` read-only), the HAL-visible control names and PCM devices.
  Not yet: jack detection (extcon-madera), the HAL's abox debug/dump files,
  capture pdata (micbias), offload, VTS, BT SCO run, DP (section 13).

## 1. Commits

| Commit | Content |
|---|---|
| e5a6f4e58 | `drivers/soc/samsung/exynos9810-abox-a2.c`, `include/soc/samsung/exynos9810-abox-a2.h`: the A2 "service" (section 3) |
| 561b25a01 | `sound/soc/samsung/crownlte/` (`abox-a5.c`, `star-a5.c`, `crownlte-a5.h`, Kconfig `SND_SOC_SAMSUNG_CROWNLTE_A5`, Makefile) + the two hook lines in `sound/soc/samsung/{Kconfig,Makefile}` |
| 0a02d573d | `exynos9810-crownlte-romram-audio-a5.dtsi`, `exynos9810-crownlte-romram-v23a-int7-audio-a5.dts` |
| b4cef6249 | `arch/arm64/configs/crownlte-audio-a5.config` |
| (this file's commit) | `Documentation/crownlte/audio-a5.md` |

ROM-RAM: branch `romram-adb-audio` 38f4528 (from `romram-adb-shub`
32396aa, so the sensor hub S2 work stays): `gen_payload.py` AUDIO_A5 +
RUN-SHEET section; ramdisk **build-37** (section 11).

No mainline file other than the two Kconfig/Makefile hook lines changes:
the 4.9 codec controls that mainline cs47l92 lacks are added by the
machine driver, not by patching cs47l92.c (section 6).

## 2. What is ported from 4.9, and what is not

4.9 sources: `sound/soc/samsung/abox/{abox.c,abox_rdma.c,abox_wdma.c,abox_if.c}`,
`include/sound/samsung/abox_ipc.h`, `sound/soc/samsung/star_madera.c`,
`sound/soc/codecs/{cs47l92.c,madera.c}`, DT `exynos9810-crownlte_eur_open_26.dts`.

| 4.9 | A5 | Notes |
|---|---|---|
| `abox.c` boot path (`abox_enable`, download, IPC, IRQ) | the A2 driver (A2/A2b/A2c, HW PASS) + the A5 service boot | not the 4.9 code: the reviewed A2 path, kept running |
| `abox.c` DAIs RDMA0-7, WDMA0-4, SIFS0-2 + `abox_if.c` UAIF0-3, DSIF | one component `crownlte-abox-a5` (node `/abox-a5`), DAI index = 4.9 order | card prefix "ABOX" as the 4.9 codec_conf, so every name is the 4.9 one |
| `abox_cmpnt_controls` (Sampling Rate/Bit Width/Min/Auto Config, Echo Cancellation, VI Sensing, Audio Mode, Sound Type, Tickle, RDMA VOL FACTOR3) | all, same names, same IPC | Tickle is a no-op (the service never suspends) |
| `abox_cmpnt_dapm_widgets/routes`, `abox_register_if()` routes | all | `SND_SOC_DAPM_DEMUX_E` re-created (not in 6.12); the flush events run on POST_PMD (4.9's "no endpoint connected" test, whose helpers 6.12 does not export) |
| firmware component controls (`ABOX_REPORT_COMPONENT`: "ERAP info ...", "OEM ...", "Speech ...", "PCM ext ...") | same protocol: descriptor read from firmware memory, control "%s %s", get = REQUEST/REPORT_COMPONENT_CONTROL (1 s), put = UPDATE | get also checks the reported ids match (4.9 did not) |
| `abox_rdma.c`/`abox_wdma.c` PCM ops | open/close/hw_params/hw_free/prepare/trigger/pointer/ack through IPC, the 4.9 messages and order | buffers: 128 KiB coherent per DMA, mapped at the 4.9 fixed IOVAs at probe (section 4) |
| RDMA5 compress (offload) | a compress device (numbering) whose open refuses | offload not ported |
| RDMA4/WDMA2 "call" (VSS) | open refuses | no modem / VSS |
| RDMA3/WDMA1 ION buffers + hwdep (mmap fd, AAudio MMAP) | normal DMA buffers, no hwdep | AAudio falls back to the legacy path |
| `abox_if.c` UAIF set_fmt/hw_params/trigger/startup/shutdown, `abox_register_bclk_usage()` | ported; 48 kHz family only | a 44.1 kHz-family UAIF rate needs a PLL_AUD rate change: refused (no PLL write in A5); the ABOX ASRC converts 44.1 kHz streams |
| `abox_hw_params_fixup_helper()` (DAPM walk) | BE fixup = the UAIF's "rate/width/channel" config; the SIF that a UAIF plays from / records into is read from the route registers, and its rate/format IPC is sent in the UAIF hw_params | 6.12's fixup has no stream argument; the result is the same for every 4.9 route |
| PM QoS, CPU gears, AUD DVFS, L2C, "try to asrc off" quirk | not ported | AUD stays at its boot level (the A2 boots ran there) |
| `abox_dump`, `abox_log`, `abox_debug` (`0.abox_debug/` files, `/sys/kernel/debug/abox/`), failsafe | not ported | the HAL uses them only for dumps after an error |
| VTS DAIs, DP DAI | placeholder DAIs ("vts-tri", "vts-rec", "audio_cpu_dummy") whose PCM open refuses | keeps PCM 13-15 |
| `star_madera.c` card, links, clocks, `uaif0/uaif2` init/ops, bias level, pin switches, "HPOUT2L/R Impedance Volume" | `star-a5.c` | impedance step 0 (no jack detection yet); capped |
| `star_madera.c` "AUXPDM Switch", "FLL2 Switch", "Sound Wakelock", "FM Mute Switch", "ABOX VSS State", EFFECT aux | not ported | none is in the HAL's control list |
| `extcon-madera.c`, `jack_madera_sysfs_cb.c` | **not ported** | section 13 |
| MAX98512, Maxim DSM | **not ported (A6)** | UAIF1 -> dummy codec |

## 3. The A2 service (e5a6f4e58)

DT `samsung,abox-a2-service` on `abox@17c50000`. After `audio selftest A2:
PASS`, still in the A2 worker (pinned, same lock audit as the boots):
watchdog live >= 20 s, diagnostic restart ready, no SysMMU fault state,
then the A2c pd-aud cycle (fresh ABOX GIC, as 4.9 runtime PM) and the
same boot path as an A2 boot up to `ABOX_RESUME`. The DSP is **not
stopped**: it runs until shutdown or the A2 watchdog deadline (700 s).
A failed service boot stops the DSP the A2 way; if it cannot be stopped,
the existing reset fallback ends the boot.

The ABOX ASoC driver (the only client) reaches the DSP through
`exynos9810_abox_svc_*()` only:

| Call | What it allows | Refuses when |
|---|---|---|
| `_ipc()` | one message through the A2 mailbox (SRAM tx, tx_ack, SGI = ipcid, 10 ms ack poll), serialized | not running, SysMMU sink pending or hold, pd-aud not proven, firmware fault, after shutdown; system messages other than SET_MODE 0x50, SET_TYPE 0x60, component control update/request 0xc1/0xc2 (no SUSPEND/RESUME, gears, VSS, L2C, debug) |
| `_sfr_read()` | ABOX SFR read below 0x3000 | as above |
| `_sfr_update()` | read-modify-write of the 4.9 ASoC registers only: QCHANNEL_DISABLE 0x38, ROUTE_CTRL0-2, SPUS_CTRL0-3, SIFS_CNT0/1, SPUM_CTRL0-3, UAIF0-4 CTRL0/1, DSIF_CTRL, RDMA3 VOL_FACTOR 0x1318 | as above; any other offset (SYSPOWER, remap, CPU) |
| `_map()/_unmap()` | IOMMU map in A2's domain, PCM windows 0x91000000..0x92ffffff only | SysMMU hold, pd-aud lost |
| `_fw_read()` | copy from the firmware DRAM window (A2's NC view) or SRAM | SRAM: as `_ipc()` |
| client `rx` | from the ABOX IRQ: every non-system message and REPORT_COMPONENT / REPORT_COMPONENT_CONTROL, also while the service is pending (the firmware reports its components right after boot done) | client detached |

A firmware `ABOX_REPORT_FAULT` or a SysMMU hold marks the service failed:
every later call refuses, and the client's `failed()` callback runs once
(under the service lock, any context; fix round 1): the ABOX ASoC driver
then disconnects every open stream from a work (section 4). Shutdown takes the IPC mutex (waits for an IPC
in flight), marks the service failed, and stops the service DSP with the
full A2 stop (SUSPEND, WFI, CPU off). System suspend stays refused (A2).
sysfs: `/sys/devices/platform/17c50000.abox/a5_service` (state, ipc counts).

## 4. ABOX ASoC (`abox-a5.c`)

- **Buffers.** 13 x 128 KiB `dmam_alloc_coherent()` (non-cacheable, 32-bit)
  at probe, mapped for good at 4.9's fixed IOVAs (`IOVA_RDMA_BUFFER(x)` =
  0x91000000 + x MiB, `IOVA_WDMA_BUFFER(x)` = 0x92000000 + x MiB) **before
  the service boot**: a firmware access to an unmapped window would be
  backed by the A2 fault sink, which then blocks the mapping. The 4.9
  driver mapped per hw_params; the firmware sees the same IOVA and sizes.
  RDMA4/RDMA5/WDMA2 get no buffer (refused at open). Buffer limit 128 KiB
  (4.9 BUFFER_BYTES_MAX), period 128 B .. 64 KiB.
- **IPC.** FE links are `nonatomic` (the IPC sleeps; 4.9 queued it to a
  work). The firmware's period message (`PCM_PLTDAI_POINTER`) stores the
  position and queues a work that calls `snd_pcm_period_elapsed()`;
  `pointer` = firmware position - IOVA (bounds-checked, warned 3x).
  `ack` sends `PCM_PLTDAI_ACK` only after the firmware asked for it.
- **Service failure** (fix round 1): `failed()` marks the driver dead and
  a work ends every open stream as DISCONNECTED (`snd_pcm_stop()` for a
  running one, the state otherwise, poll/drain waiters woken, as
  `snd_pcm_dev_disconnect()`); the triggers then skip the IPC, opens
  refuse, and every svc call refuses: no ABOX access after the failure.
- **hw_free** waits up to 40 ms for the DMA enable bit to clear (4.9
  barrier), playback then 0.6-1.2 ms (UAIF FIFO).
- **UAIF**: start = bit clock + gate on, pins to I2S (per-UAIF pinctrl
  state), capture data mode; hw_params = AUDIF 73.728 MHz (4.9 rule with
  uaif_max_div 512) + bclk = rate x channels x width, CTRL1 format/slots;
  trigger = SPK/MIC enable (playback disable at shutdown, 4.9); stop =
  pins idle (func 0, pull-down), clocks off. `set_fmt`: 6.12 hands the CPU
  DAI the link format flipped, so the 4.9 "codec slave" (CBS_CFS) arrives
  as BP_FP and sets UAIF MODE=1 (ABOX master), as 4.9.
- **Speaker gate:** UAIF1 `startup` refuses (-EPERM, counted); "UAIF1
  SPK" and "UAIF4 SPK" accept only RESERVED; firmware controls "ERAP info
  DSM On"/"Bypass On" and "VI Sensing" accept only 0 (G5: DSM/bypass).
  UAIF1 has no clocks and no pin state, so its pins are never muxed.

## 5. The card (`star-a5.c`)

PCM / DAI-link table, = 4.9 `star_dai[]` (what `/proc/asound/pcm` shows;
`audio selftest A5` compares every row):

| # | Link | 4.9 `/proc/asound/pcm` id | Kind | Back end / codec |
|---|---|---|---|---|
| 0-7 | RDMA0-7 | "RDMAn (*)" playback 1 | DPCM FE | RDMA5: compress FE (comprC0D5, refuses) |
| 8-12 | WDMA0-4 | "WDMAn (*)" capture 1 | DPCM FE | |
| 13 | VTS-Trigger | "VTS-Trigger snd-soc-dummy-dai-13" capture 1 | placeholder, refuses | |
| 14 | VTS-Record | "VTS-Record snd-soc-dummy-dai-14" capture 1 | placeholder, refuses | |
| 15 | DP Audio | "DP Audio snd-soc-dummy-dai-15" playback 1 | placeholder, refuses | |
| 16 | UAIF0 | internal | BE | CS47L93 `cs47l92-aif1`, I2S, ABOX master |
| 17 | UAIF1 | internal | BE | dummy (amps, A6); never starts |
| 18 | UAIF2 | internal | BE | CS47L93 `cs47l92-aif3` |
| 19 | UAIF3 | internal | BE | dummy (BT SCO) |
| 20 | DSIF | internal | BE | dummy; refuses (DSD) |
| 21-23 | SIFS0-2 | internal | BE | dummy |
| 24 | CPU-DSP trace | compress (codec) | codec compress | `cs47l92-cpu-trace` / `cs47l92-dsp-trace` |

HAL links used: 0 primary, 2 low latency, 3 jam, 5 offload (refuses), 4/10
baseband (refuse), 8 call forwarding, 9 capture, 13/14 VTS (refuse), 15 aux
digital (refuses), 24 call record / codec dump. Trigger order as 4.9
(playback: back ends first on start, FE first on stop; capture reverse).

Codec clocking as 4.9: at BIAS_STANDBY (from OFF) MCLK1 = AP CLKOUT0
(PMU 0x14060a00: select TCXO, clear disable, read back; restored at
BIAS_OFF; refused if CLKOUT0 is in use with another source), SYSCLK =
FLL1 from MCLK1 26 MHz -> 98.304 MHz; UAIF0 init: SYSCLK, ASYNCCLK (FLL2),
DSPCLK 147.456 MHz, OUTCLK = ASYNCCLK, AIF1 on ASYNCCLK; UAIF0 prepare:
UAIF0 bit clock free-running (Q-channel off, 4.9 set_tristate), ASYNCCLK
= FLL2 from the AIF1 bit clock (rate x width x 2); UAIF0 shutdown (codec
idle): HPOUT2 enables off, ASYNCCLK/FLL2 off, Q-channel back. UAIF2: AIF3
on SYSCLK.

Registration: polled every 500 ms; only once `exynos9810_audio_a3_passed()`
and the A2 service runs (give up after 600 s, logged). Then the card keeps
the codec MFD runtime-resumed (**one LDO34 on** for the rest of the boot
instead of one per stream; A3 budget 7 in this build: probe 2 + A3 1 + card
1). The card refuses to probe if any `maxim,max98512` node is enabled.

## 6. Codec controls, the HPOUT2 cap and the output gate

Mainline cs47l92 lacks four 4.9 controls that the Lineage mixer_paths
sets; the card adds them to the codec component (4.9 definitions):
"Output Rate 1" (OUTPUT_RATE_1 bits 15:11, `madera_rate_put()`, the HAL
selects "ASYNCCLK rate 1" so the output path runs in the AIF1 domain),
"ASYNC Sample Rate 2", "HPOUT2 DRE Switch" (0x440 bits 3:2, under the DAPM
lock as 4.9), "HPOUT2 EDRE Switch" (0x448 bits 3:2). Plus the 4.9 machine
controls "HPOUT2L/R Impedance Volume" (capped, step 0).

**HPOUT2 volume cap** (compile time, `static_assert`; lifting it needs a
rebuild in a later stage):

| Control | Register | Cap |
|---|---|---|
| "HPOUT2 Digital Volume" (L/R) | DAC_DIGITAL_VOLUME_2L/2R 0x419/0x41d bits 7:0 | <= 0x30 = -40 dB (0x80 = 0 dB, 0.5 dB steps), the A4a level |
| "HPOUT2L/R Input 1..4 Volume" | OUT2L/RMIX_INPUT_n_VOLUME 0x691..0x69f bits 7:1 | <= 0x40 = 0 dB (range -16..+8 dB) |
| "HPOUT2L/R Impedance Volume" | 0x419/0x41d bits 7:0 | <= 0x30 |

Enforcement: (1) ASoC `platform_max` (`snd_soc_limit_volume()`: info
reports the cap, `snd_soc_put_volsw*()` rejects above it, and the current
value is clipped at registration: the codec reset default is 0 dB); (2) a
wrapper on the control's put that refuses above the cap (counted in the
log); (3) a register check (fix round 1: every regmap read and write
checked, each corrected field read back and verified) **before the codec
writes an HPOUT2 enable**: card supply widgets "A5 HPOUT2L/R Guard" feed
the codec's OUT2L/OUT2R PGAs, and DAPM powers supplies before PGAs in
every power-up sequence, including one caused by a control change; also
before every UAIF0 stream (prepare: an error refuses the stream) and after
the HEADPHONE endpoint changes. Anything above the cap is written back and
counted (`clamped=`). If a field cannot be read, written or verified, the
card **fails closed**: HPOUT2 muted and every codec output enable cleared
(best effort), then the A3 codec power cut (rail closed for the boot,
bounded verified LDO34 off). If the off is confirmed the boot **goes on**
with audio blocked (fix round 2, daily-driver policy): the codec regmap
goes cache-only, and every open and prepare on the card (front ends, both
codec links UAIF0/UAIF2, every other back end, the trace link) is refused
with one log line ("audio blocked for this boot ...") and then only
counted (`blocked_refusals=` in the self-test, `/sys/devices/platform/
sound/audio_blocked`). Only if the LDO34 off cannot be confirmed (the A3
unsafe latch) does the boot end (A3 end-trial path). Compressed opens and
set_params (RDMA5, the trace link) are refused the same way (fix round 3).

**Codec quarantine before the rail cut** (fix round 3): nothing may reach
the unpowered CS47L93 over SPI. Every bus path of the madera MFD goes
through its two regmaps, and both go cache-only (the operation in flight
completes under the regmap lock; afterwards writes only update the cache
and volatile reads return -EBUSY). Async paths audited:

| Path | Bus access | Handling |
|---|---|---|
| madera host IRQ: regmap-irq thread, DSP IRQ1, DSP bus-error IRQ | 16-bit regmap | `disable_irq_nosync()` (no wait: a handler in flight only reaches the cache-only regmaps; waiting under the DAPM lock could deadlock) |
| wm_adsp boot work (DSP firmware download, queued at DSP PRE_PMU), cs_dsp | 32-bit regmap (raw writes) | 32-bit regmap cache-only, then `cancel_work_sync()` (the work never takes the DAPM lock) |
| wm_adsp control work | none (kcontrol creation) | none needed |
| arizona-micsupp CP check work | 16-bit regmap + DAPM lock | regmap cache-only; not waited for (it takes the DAPM lock) |
| madera runtime PM | regulator first, then regmap | the card holds a reference; a resume fails at the closed DCVDD rail before any SPI |
| DAPM power changes, FLL lock polls, control writes, pinctrl, MICVDD regulator | 16-bit regmap | cache-only |
| extcon-madera (jack) | - | not built in A5; the jack stage must hook into this quarantine |
The card registration itself refuses if the initial clip is not verified. With the cap the DAC output is at
most -40 dBFS for a full-scale signal: the digital mixer and EQ paths
saturate at full scale before the DAC volume, and no HPOUT2 analogue gain
exists on this codec.

**Output gate:** "HPOUT1L/R", "HPOUT3L/R" (4.9 "RECEIVER", wiring unknown:
R8) and "SPKDAT1L/R" mixer inputs 1..4 accept only "None" (refusals count
as `speaker_routes_dropped`); the same register check clears any of these
mixer sources and any OUT1/OUT3/OUT5 enable bit it finds (counted, verified).
A card supply "A5 Output Gate" feeds OUT1L/R, OUT3L/R, OUT5L/R: if one of
them ever starts to power up (only possible past the mixer gate), the card
fails closed before its enable bit is written (fix round 1).

**Codec links stereo only** (fix round 1): UAIF0 and UAIF2 run 2-channel
I2S (madera frames I2S as two slots; the 4.9 HAL uses 2 channels there).
"ABOX UAIF0/UAIF2 channel" accept only 2, and the link hw_params refuse
anything else. FLL2's reference is the BCLK the UAIF drives, rate x
channels x width (1.536 MHz at 48 kHz/16 bit). The
4.9 card routes RECEIVER <- HPOUT3 and SPEAKER <- amp "HiFi Playback" are
not added.

## 7. Every hardware write, and its guard

| When | Write | Guard |
|---|---|---|
| boot, A2 (unchanged) | A2/A2b/A2c writes (PMU ABOX CPU, SYSREG, GIC, SRAM/DRAM, SysMMU, pd-aud cycle) | A2 gate, watchdog deadline 700 s, fault sink/hold |
| ~75 s, A5 service boot | the same as one A2 boot (pd-aud cycle + boot), DSP left running | only after an A2 PASS; wdt >= 20 s left, restart ready, no fault state |
| boot, madera probe (A3 + this DTB) | codec reset/patch/LDO34 as A3; **new:** madera IRQ chip masks, GPIO5-8/13-16 to AIF1/AIF3 function (bus-hold), input mode / DMIC reference / OUT3 mono registers, MICVDD regulator voltage (3.0 V default constraints), cs47l92 probe (volume-update latch bits, DSP init without firmware) | no output enable; A3 checks all 16 enable registers clear at 115 s |
| boot, `/sound` probe | AP pin gpa2-2 EINT, no pull | none needed (input) |
| ~116 s, card registration | ABOX UAIF0-3 CTRL0/1 format bits (set_fmt), codec clocks config (SYSCLK/ASYNCCLK/DSPCLK/OUTCLK selects), HPOUT2 volumes clipped to the cap, the codec runtime-resumed (LDO34 on via A3 policy) | A3 PASS + service running; caps applied before the card is usable |
| HAL / mixer use | ABOX route/SPUS/SPUM registers (DAPM), IPC config, codec mixer/routing | speaker gate (section 4/6), HPOUT2 cap, SFR allow-list (A2) |
| stream start (UAIF0) | PMU CLKOUT0 select/enable, FLL1/FLL2, ABOX bclk/AUDIF divider (CMU), UAIF pins (pinctrl_aud), UAIF enable, Q-channel | register check before every UAIF0 stream; 48 kHz family only (no PLL) |
| stream stop | the reverse, CLKOUT0 restored at BIAS_OFF | |
| shutdown | codec output enables off (card), service DSP stopped (A2) | |

Never written: MAX98512 (no driver, no node, HSI2C18 disabled), DSM
parameters, `/efs`, PMIC except LDO34 enable bits through the A3 policy,
PLL_AUD, ABOX SYSPOWER/remap/CPU registers from the ASoC side, UAIF1 pins.

## 8. Self-test A5 (`audio selftest A5:`)

At max(`samsung,audio-a5-selftest-ms` = 150 s, card + 20 s): card
instantiated; every link vs the table of section 5 (kind, `/proc/asound/pcm`
id, playback/capture counts; each PCM row printed in `/proc/asound/pcm`
format, every mismatch printed); the 141 control names of `VABI
raw/mixer-ctls.txt` (each missing one printed; expected missing: the four
amp controls "One Stop Mode", "SPK Analog Left/Right Gain", "Rcv Digital
Gain", and "MICBias Bypass Mode", which the 4.9 kernel never had either);
amp=unbound (no enabled `maxim,max98512` node); HPOUT2 registers within the
cap and no gated output cleared; the A2 service running.

PASS (expected, no headset needed):

    audio selftest A5: PASS amp=unbound links=25 missing_ctls=5 speaker_routes_dropped=<n> pcm_mismatch=0 unexpected_missing=0 fw_components=<c> fw_ctls=<m> hpout2_cap=0x30 over_cap=0 clamped=0

`speaker_routes_dropped` counts HAL attempts since boot (Android routes
media to the speaker when no headset is detected, which sets "ABOX UAIF1
SPK"; a non-zero count is expected once the HAL ran and is not a failure).
Result also in `/sys/devices/platform/sound/a5_result`, counter in
`.../speaker_routes_dropped`.

The other expected lines of a boot: `audio selftest A2: PASS ...` (60-95 s),
`audio selftest A2: A5 service: ABOX firmware CRL0 running after <n> ms`,
`audio A5: firmware component <id> "<name>": <n> controls` (one per
component), `audio selftest A3: PASS ...` (115 s), `audio A5: card
"Star-Madera" registered`, `audio A5: HPOUT2 cap 0x30 (-40 dB) and mixer
input cap 0 dB in place (<n> register(s) brought down) ...`.

## 9. Failure signatures

| Signature | Meaning |
|---|---|
| `audio selftest A5: FAIL card=not-registered abox-service=...` | A2 did not pass or the service boot failed (see the A2 lines) |
| `... (after 600000 ms: abox service ..., A3 not passed)` | A3 failed or never ran; nothing of the card was touched |
| `... card=not-registered (<err>)` | a DAI/component missing: codec not probed (madera IRQ, pinctrl), abox-a5 deferred (A2 not bound) |
| `pcm NN MISMATCH` / `pcm_mismatch=` | the 4.9 PCM order is broken (R5): the HAL would open the wrong device; do not run the HAL |
| `missing control "..."` other than the five expected | a HAL route will fail to apply: firmware components not reported (`fw_components=0`: REPORT_COMPONENT not seen), or a codec name missing |
| `hpout2-cap` / `over_cap>0` / `clamped>0` | a register above the cap was found (and written back): stop, investigate |
| `HPOUT2 cap / output gate not verified: muting, codec power cut, audio blocked for this boot` + `codec power cut confirmed ...` | a cap/gate register could not be read, written or verified, or a gated output started to power up: the card failed closed, audio off for the boot (fix round 2) |
| `codec power cut NOT confirmed (...): the LDO34 rail is unsafe, ending the boot` | the A3 verified off failed: the boot ends (A3 end-trial) |
| `audio blocked for this boot (...): <link> open/prepare refused` | the first refusal after a fail-closed; later ones only counted |
| `RDMAn: ABOX service failed, stream disconnected` | the service failed during a stream: the stream ended DISCONNECTED |
| `UAIF0: N channels refused (stereo I2S only)` | a non-stereo UAIF0/UAIF2 configuration |
| `abox-service` | the service stopped (firmware fault, SysMMU hold): all PCM opens fail with -ENODEV |
| `IPC ... not acked`, `firmware control ...: no report within 1000 ms` | firmware not answering (A2 log tail) |
| `RDMA0: firmware pointer ... outside` | IOVA/buffer mismatch with the firmware |
| `PCM window ... not mapped ... fault sink` | a firmware access hit the window before the mapping |
| `UAIFn ... needs PLL_AUD` | a 44.1 kHz-family UAIF rate was set |
| audioserver restarting before ~116 s | expected: the card appears only after the A3 PASS (section 13) |

## 10. Test plan (when tests resume; nothing was run)

Vehicle: ROM-RAM (`pack-romram-audio-a5`), READY/PROBE/START as usual;
runs to the 600 s ramdisk reboot (A2 watchdog deadline 700 s).

**Without a headset** (anyone, no audio possible):
1. Kernel log: the lines of section 8; `audio selftest A5: PASS`.
2. `cat /proc/asound/cards` (card 0 "Star-Madera"), `cat /proc/asound/pcm`
   (00..15 as section 5, no 05, no 16-24), `ls /dev/snd` (pcmC0D0p..,
   comprC0D5, comprC0D24, controlC0), `tinymix -D 0` (control list; compare
   with mixer-ctls.txt), `cat /sys/devices/platform/17c50000.abox/a5_service`.
3. HAL: `android.hardware.audio.service` / `vendor.audio-hal` stays up
   after ~120 s (no restart loop afterwards: `logcat -b all | grep -i
   "audio\|proxy"`), `dumpsys media.audio_flinger` lists the primary
   module and its outputs; `dumpsys audio` shows the speaker as the media
   device (no jack detection yet).
4. No xruns: `logcat | grep -i underrun` while the HAL idles; play a
   ringtone/notification preview: HAL opens pcm 0 (or 2), the stream runs
   (proc `/proc/asound/card0/pcm0p/sub0/status` RUNNING, hw_ptr moving),
   **silent** (speaker route: UAIF1 refused, counted; codec HPOUT2 off
   because the speaker route does not select it).
5. `speaker_routes_dropped` > 0 after step 4, HPOUT2 registers capped
   (`tinymix "HPOUT2 Digital Volume"` reads <= 48).
6. Capped playback to the headset path with nothing plugged (section 10
   last item) only by hand: `tinymix` the media-headset controls and
   `tinyplay` a -20 dBFS file: the stream must run; nothing can be heard.

**Is playback into HPOUT2 with nothing plugged acceptable?** Yes, and it
is not refused: (a) without jack detection the kernel cannot know whether
a plug is present, so a refusal would also block the real headset test;
(b) HPOUT2 is a ground-referenced headphone driver with short-circuit
protection, an open jack is a lighter load than any headphone, and 4.9
itself drives HPOUT2 whatever the jack state when a route selects it
(e.g. speaker+headset routes); (c) the level is capped at -40 dB, the A4a
level; (d) no speaker, earpiece or amp is in this path. Android itself
never selects the headset route without a jack event, so in normal use
HPOUT2 stays off until jack detection exists.

**A4b with the owner and a wired headset** (held away from the ears, G2):
1. `tinymix -D 0` the media-headset path by hand (mixer_paths
   `route-sifs0-to-uaif0` + `dev-headset`): "ABOX SPUS OUT0"=SIFS0, "ABOX
   SPUS ASRC0"=On, "ABOX UAIF0 SPK"=SIFS0, "Output Rate 1"="ASYNCCLK rate
   1", "HPOUT2L Input 1"=AIF1RX1, "HPOUT2R Input 1"=AIF1RX2, "HPOUT2
   Digital Switch"=1 (the HAL defaults at init set the rest).
2. `tinyplay /data/local/tmp/1k_-20dBFS_48k_s16_stereo_3s.wav -D 0 -d 0`:
   exits 0, kernel `RDMA0: total ... 48000 Hz`, `UAIF0 P: 48000 Hz 16 bit 2
   ch, bclk 1536000 Hz`, `UAIF0 pins muxed`, no `IPC ... failed`, no xrun;
   owner hears a quiet 1 kHz tone (-20 dBFS at -40 dB = -60 dBFS at the
   DAC). Then `tinymix "HPOUT2 Digital Volume" 60` must fail (EINVAL).
3. Failure signatures: silence with the stream running -> FLL2 not locked
   to the AIF1 bit clock (codec log), UAIF0 format/master (CTRL0 bit 2 must
   be 1), "Output Rate 1" not ASYNCCLK; `IPC ... not acked` -> firmware.
**A4c (optional) headset/DMIC capture:** `tinycap` 3 s on pcm 9 (WDMA1)
with `route-headset-mic` / `dev-main-mic` + "ABOX NSRC0"=UAIF0, "ABOX
SIFM0"=WDMA; RMS above the noise floor. Expect weak or no mic signal
until the micbias pdata is ported (section 13).
**A5 Android side (needs jack detection first, section 13):** wired
headset routing on insert, `dumpsys audio` shows
AUDIO_DEVICE_OUT_WIRED_HEADSET, media plays at the capped level, recorder
app captures the headset mic.

## 11. ROM-RAM (build-37)

Branch `romram-adb-audio` 38f4528 = `romram-adb-shub` 32396aa (S2, build-36)
+ AUDIO_A5: the vendor HAL needs nothing new in the container (HAL,
mixer_paths, calliope firmware on the read-only VENDOR image; ueventd
serves `/vendor/firmware`; `/dev/vts_fio_dev` stays absent, the HAL never
opens it). AUDIO_A5=1 requires the EFS_RO set to carry `/efs/maxim` as the
phone has it (dir 0770, `rdc_cal`, `rdc_cal_r`, `temp_cal` 12 bytes each,
audioserver:audio 0660) and logs the vendor audio files' sha256.

| Item | Value |
|---|---|
| EFS input | `/mnt/ssd/a5/efs-ro-a5` (0700): the S2 set + `maxim_rdc_cal` f1ddde4d..., `maxim_rdc_cal_r` 04186c78..., `maxim_temp_cal` b718e9a7... (from EFS.img 20261105-215828 add9ce72..., mounted read-only from a copy under /mnt/ssd/a5 that was deleted afterwards) |
| build | `ADB=1 ADB_ROOT=1 ADB_PUBKEY=rom-ram/adb-host-key/adbkey.pub EFS_RO_DIR=/mnt/ssd/a5/efs-ro-a5 SHUB_S2=1 AUDIO_A5=1 build.sh rom-ram/build-37`, host test PASS (155 manifest entries, efs-ro 24 files) |
| ramdisk | `rom-ram/build-37/diagnostic-initramfs.cpio.gz` sha256 8c6bdaee810fbecc7455479e31ec96f6fba98970e4b1e9c9fc87f094f80b09a3 (0600) |
| vendor files seen | mixer_paths.xml a8df62b0..., audio_policy_configuration.xml 2fe6f354..., audio.primary.universal9810.so 84438f77... (64) / 326058f4... (32), libaudioproxy.so 4b01d7ca... / e6311605..., calliope_sram b24bf5fa..., dram 2c26b1c4..., iva 238fac89... |

With this (non-sensor) kernel the SHUB_S2 runtime steps only log (Yama
absent: the hub stays closed). The calibration files are read by nothing
in A5; the vendor init `mkdir /efs/maxim`/chown/chmod fail harmlessly on
the read-only copy.

## 12. Build and artifacts

| Item | Value |
|---|---|
| tree | `/mnt/ssd/a5/src` (worktree, branch `crownlte-audio-a5`), build `/mnt/ssd/a5/out` (`make O=/mnt/ssd/a5/out ARCH=arm64 LLVM=-18`) |
| W=1 | `sound/soc/samsung/crownlte/`, `drivers/soc/samsung/exynos9810-abox-a2.o`: no warnings |
| Image | sha256 7987ffc7804dded328a7141d2bc0435b459285ce82e73ae9ce2936e5ca0d6ff5 (29.8 MB; sound core + ASoC + madera codec + wm_adsp add ~4 MB) |
| config | `arch/arm64/configs/crownlte-audio-a5.config` aeade602... = A4 config + SOUND, SND, SND_SOC, SND_SOC_SAMSUNG, SND_SOC_SAMSUNG_CROWNLTE_A5, SND_COMPRESS_OFFLOAD, REGULATOR_ARIZONA_MICSUPP (+ what they select) |
| DTB | `exynos9810-crownlte-romram-v23a-int7-audio-a5.dtb` e60f39c06489521eaedc9cb2b0de3e830c1ce309c328b1b5d97c9ec4d614aa9e (`/mnt/ssd/a5/dtb/`; semantic diff vs A4: `a4-to-a5.semantic.diff`: C2 not armed, 0xff607000 reserved no-map, no amp node) |
| pack | `rom-ram/pack-romram-audio-a5` via `/mnt/ssd/a5/scripts/pack-a5.sh`: recovery.img sha256 **56c1427524140aec9a54da2b67f6767dc38355b3b75e2ef12e3d4e63c8345077** (68149248 bytes, 0600), shim bbea959, parent a8198be0, restore 8763860c |
| PC copy | `C:\Users\Patrick\tools\trial-romram-20261104\audio-a5\` (r0: manifest.json and PROVENANCE.txt kept, recovery.img deleted after r1 verified) |
| **r1** (fix round 1) | kernel 252ef129b, Image 5651a420c1806c4daa59d1beb1d2f5eb2e7c41749750b41527d521d97be9bfd3, DTB and ramdisk unchanged (e60f39c0, build-37 8c6bdaee); `rom-ram/pack-romram-audio-a5-r1` via `/mnt/ssd/a5/scripts/pack-a5-r1.sh`: recovery.img sha256 **b7891cadd47289e3d05391aab298b16f4e2db71319f1a9901132e74b56fdcdb4** (68149248 bytes, 0600), loader e0597b8c; PC `C:\Users\Patrick\tools\trial-romram-20261104\audio-a5-r1\` (sha256 verified; recovery.img deleted after r2 verified). Superseded by r2: do not run |
| **r2** (fix round 2) | kernel ae4efd6e6, Image 123c484c46fc0f46ffa7f69327e3b93e621f15ae13f6398258ddcf46101526f8, DTB and ramdisk unchanged (e60f39c0, build-37 8c6bdaee); `rom-ram/pack-romram-audio-a5-r2` via `/mnt/ssd/a5/scripts/pack-a5-r2.sh`: recovery.img sha256 **cf74c3a5f0868c2a8360f986d6b31157529cbc32cee311df6e15d04147e29446** (68149248 bytes, 0600), loader 6fe2dc60; PC `C:\Users\Patrick\tools\trial-romram-20261104\audio-a5-r2\` (sha256 verified; recovery.img deleted after r3 verified). Superseded by r3: do not run |
| **r3** (fix round 3) | kernel f550fed52, Image 70f00a684bc92ca30659967ce9d7660b50f136d2143a6ade8dc6b47d86d693bf, DTB and ramdisk unchanged (e60f39c0, build-37 8c6bdaee); `rom-ram/pack-romram-audio-a5-r3` via `/mnt/ssd/a5/scripts/pack-a5-r3.sh`: recovery.img sha256 **1f1484dc737f03de4ed61b23740067fd421c681c2aeeeeaf368d2869c33ec190** (68149248 bytes, 0600), loader 3ec4d35c; PC `C:\Users\Patrick\tools\trial-romram-20261104\audio-a5-r3\` (sha256 verified; recovery.img deleted after r4 verified). Superseded by r4: do not run |
| **r4** (fix round 4) | kernel d91820c4f, Image 534ab0d8b9f85521f437f85beadfa9f39a0099999226840e7491cf8e9f040530, DTB and ramdisk unchanged (e60f39c0, build-37 8c6bdaee); `rom-ram/pack-romram-audio-a5-r4` via `/mnt/ssd/a5/scripts/pack-a5-r4.sh`: recovery.img sha256 **8f1111b680e033a1e9247484724faf11d4f213777172ffba0be6529106f665a3** (68149248 bytes, 0600), loader 5defc75f; PC `C:\Users\Patrick\tools\trial-romram-20261104\audio-a5-r4\` (sha256 verified). Current |

The recovery image contains device data (MAC/BT addresses, sensor and
speaker calibration); do not publish.

## 13. What remains for A5

1. **Jack detection**: port `extcon-madera.c` (4.9, 3.7k lines: accessory
   detect, HP impedance, mic detect, buttons, moisture) onto the mainline
   madera core with the 4.9 `cirrus,accdet` pdata and the input device
   (SW_HEADPHONE_INSERT/SW_MICROPHONE_INSERT, KEY_MEDIA...), plus
   `/sys/class/audio/earjack/*` (`jack_madera_sysfs_cb.c`) and the
   impedance step for "HPOUT2L/R Impedance Volume" (still under the cap).
   Lineage's jack mechanism (input switch vs extcon uevent) to be read
   from the framework overlay first (design 7.5). Until then Android never
   routes to the headset by itself.
2. **Capture pdata**: MICBIAS1 1.8 V / MICBIAS2 2.8 V ext-cap (4.9 nodes;
   mainline has no DT for them), the `cirrus,gpsw` setting, then A4c.
3. HAL debug files (`0.abox_debug/{gpr,calliope_*}`, `/sys/kernel/debug/abox/`)
   so `calliope_dump` works after an error; `/data/vendor/log/abox`.
4. Card registration earlier than the A3 self-test at 115 s (the HAL
   restarts until then): move A3 earlier or let the card wait only for the
   codec rail policy, after the HW run proves A5.
5. Later stages as the design: compressed offload (RDMA5), AAudio MMAP
   (ION/hwdep), BT SCO on UAIF3 (run), USB audio, VTS, DP audio, AUD DVFS /
   PM QoS, ABOX runtime PM + system suspend (the service never suspends;
   system suspend is refused while it runs), the DSM/amps (A6).

## 14. Risks

| # | Risk | Status in A5 |
|---|---|---|
| R1 | speaker overdrive without DSM | no amp driver or node, UAIF1 never starts, its pins never muxed; the card refuses if an amp node is enabled |
| R5 | ASoC conversion moves PCM numbers -> HAL opens the wrong device | the link table is the 4.9 one, compared row by row at every boot (`pcm_mismatch`); a mismatch is a FAIL and the HAL must not be used |
| R6 | the HAL sets amp/DSM controls or `erap-dsm-bypass` | amp controls do not exist (HAL errors only); "ERAP info DSM On"/"Bypass On"/"VI Sensing" accept only 0, counted |
| R8 | HPOUT3 wiring unknown | HPOUT3 (and HPOUT1, SPKDAT1) mixers accept only None; the 4.9 RECEIVER route is not added; enables found are cleared |
| A5-1 | the firmware runs for the whole boot (no 4.9 runtime suspend) | power cost only; the A2 containment holds (SysMMU translating, fault sink); system suspend refused |
| A5-2 | IPC from process context with a 10 ms spin (4.9 did the same from a work) | serialized; refused after any fault |
| A5-3 | a firmware access to an unmapped PCM window before the mapping | the windows are mapped at boot before the service boot; a failure is logged and the DMA refuses to open |
| A5-4 | the codec stays powered while the card is up (one LDO34 on) | inside the A3 policy (budget 7, ~4 used); `DCVDD` off only at shutdown (A3 shutdown path) |
| A5-5 | the 4.9 fixup was a DAPM walk; A5 reads the route registers | equal for every 4.9 mixer_paths route; a route through SIFMS/RECP gets no automatic SIF config (4.9 synced it from the master) |
| A5-6 | the card appears at ~116 s, the HAL starts earlier | audioserver restarts until then (expected, section 13 item 4) |

## 15. Fix log

### Fix round 1 (Sol R1 on 6fbd208ca: CHANGES, 4 should + 4 nits)

| Item | Change |
|---|---|
| S1 cap check fails open on codec I/O errors | `star-a5.c` `a5_cap_field()`/`a5_check_codec()`: checked `regmap_read()`/`regmap_update_bits()`, each corrected field read back and verified, first error returned; `a5_enforce()` returns it; UAIF0 prepare refuses on error; `a5_fail_closed()`: mute + output enables off, A3 codec power cut, end of boot, later streams refused; registration refuses on error |
| S2 HP event runs after the output enable | `star-a5.c`: supplies "A5 HPOUT2L/R Guard" (PRE_PMU) on the codec OUT2L/OUT2R PGAs, check before every HPOUT2 power-up (also control-driven); "A5 Output Gate" supply on OUT1/OUT3/OUT5 fails closed; the HEADPHONE event stays as a post check |
| S3 firmware crash leaves streams hanging | `exynos9810-abox-a2.h/.c`: `abox_svc_client.failed()` called once from `a2_svc_fail()`; `abox-a5.c` `a5_svc_failed()` + `a5_dead_work()`: every open stream DISCONNECTED (stop if running, waiters woken), triggers skip the IPC, opens refuse |
| S4 ABBA a->lock vs controls_rwsem | `abox-a5.c` `a5_comp_work()`: descriptors read and claimed under the new `comp_mutex`, controls added with no driver lock held; `cmpnt` under `comp_mutex`, the work is cancelled before the component goes |
| S5 retry after a partial descriptor read | `abox-a5.c` `a5_fw_comp_read()`: built in local state, published only on success (devm release action per component) |
| S6 PCM window check underflow | `exynos9810-abox-a2.c` `a2_svc_pcm_window()`: `iova < END` before `END - iova` |
| S7 clock setup errors swallowed | `star-a5.c` `a5_set_bias_level()`: first error returned, MCLK/SYSCLK/FLL1 unwound; BIAS_OFF returns the first error; `a5_uaif0_prepare()`: tristate result checked, ASYNCCLK/FLL2 errors returned with unwind |
| S8 FLL2 slots vs UAIF0 channels | stereo only on the codec links (UAIF0, UAIF2): channel control and link hw_params refuse non-stereo; FLL2 ref = rate x channels x width (= the UAIF BCLK) |

### Fix round 2 (Sol R2 on 7a055f737: S1, S2, S5, S6, S7, S8 resolved; 1 should + 3 nits left)

| Item | Change |
|---|---|
| R2-S1 boot ended on a recoverable audio failure | `star-a5.c` `a5_fail_closed()`: mute/outputs-off attempts and the A3 verified LDO34 off kept; the boot ends only if the off is not confirmed (A3 unsafe latch); otherwise audio stays blocked (codec regmap cache-only) and `a5_blocked()` refuses every open/prepare on every link (default link ops `a5_link_ops`, UAIF0/UAIF2 ops included) with one log line, then a counter (`blocked_refusals`, sysfs `audio_blocked`) |
| R2-S2 comp_work could capture a removed component | `abox-a5.c` `a5_cmpnt_remove()`: cmpnt cleared under comp_mutex first, then `cancel_work_sync()` |
| R2-S3 probe error / remove left callback work queued | `abox-a5.c` `a5_quiesce()`: detach from the service, then cancel comp_work, dead_work and the period works; used by the probe error path and `a5_remove()` |
| R2-S4 a failed control creation was never retried | `abox-a5.c`: per control `.added` and a name allocated once; a component is `complete` only when all its controls are on the card; incomplete ones are retried at every later report / component probe; duplicates tracked separately (`.dup`) |

### Fix round 3 (Sol R3 on e2c890074: R1-S3, R1-S4, R2-S2, R2-S3 resolved; 1 should + 2 nits left)

| Item | Change |
|---|---|
| R3-S1 only the 16-bit regmap was quarantined | `star-a5.c` `a5_quarantine_codec()`, called by `a5_fail_closed()` before the A3 power cut: madera host IRQ off (nosync), 16-bit and 32-bit regmaps cache-only, wm_adsp boot work cancelled; async-path audit in section 6 |
| R3-S2 compressed opens not guarded | `star-a5.c` `a5_link_compr_ops` (startup, set_params -> `a5_blocked()`) on every link (RDMA5 compress FE and the trace link included) |
| R3-S3 registration state survived component removal | `abox-a5.c` `a5_cmpnt_remove()`: after clearing cmpnt and draining the work, every `.added`, every `.complete` and `nctl_registered` reset (names kept) |

### Fix round 4 (Sol R4 on a8762f33c: R2-S1, R2-S4, R3-S1, R3-S3 resolved; 1 nit left)

| Item | Change |
|---|---|
| R4-S1 RDMA5 compressed opens bypassed the block accounting (the component .open runs before the link compr_ops) | `abox-a5.c` `a5_compr_open()` calls the new `crownlte_a5_card_blocked()` (`star-a5.c`, exported, = `a5_blocked()` for the Star-Madera card) first, then refuses the unported offload |
