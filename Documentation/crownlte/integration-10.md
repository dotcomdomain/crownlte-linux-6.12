# crownlte integration 10: integration 9 + audio A4a/A5/A5b

Branch `crownlte-integration-10` from `crownlte-integration-9` 509d3047c (int9, Sol-approved,
plus the owner's comment-only fix). Build only; this combination has not run on the phone.

| Branch | Tip merged | State |
|---|---|---|
| `crownlte-integration-9` | 509d3047c (base) | Sol-approved; int9 pack built, not run |
| `crownlte-audio-a5b` | c50e764d6 | Sol-approved; **never run on hardware**. History: audio-a4 (A4a tone) -> audio-a5 (A4b ABOX ASoC + exact-4.9-PCM card + HPOUT2 cap + speaker gate + audio-only quarantine) -> audio-a5b (extcon-madera jack, MICBIAS/capture, early card + ABOX cache/replay, firmware controls pre-registered). Docs: `audio-a4.md`, `audio-a5.md`, `audio-a5b.md` |

A5b's base (b8baaf18d) already contains A3 and A2c, which int8/int9 also have.

Commits:

```
7f58f8fe5 Merge crownlte-audio-a5b (c50e764d6) into crownlte-integration-10
6b1012e28 crownlte audio: A5 service under the no-deadline A2 gate, bounded; card retry; loglimit
4fc4ec902 arm64: dts/configs: crownlte integration-10 trial and daily DTBs, int10 config
(this doc)
```

## 1. Conflicts and resolutions (7f58f8fe5)

| File | Conflict | Resolution |
|---|---|---|
| `drivers/soc/samsung/Makefile` | object lists | both: `crownlte-sec-class.o` (S2) and `exynos9810-audio-a4a.o` |
| `include/soc/samsung/acpm_mfd.h` (2 hunks) | A4a raised the LDO34 per-boot cap to `ACPM_MFD_CODEC_MAX_ON` 7 (madera 2 + A3 1 + three A4a tones + 1 spare); int8 had replaced that cap with a rate limit + backoff | int8's backoff kept (60 "on" per 60 s, then 10 s doubling to 5 min; owner rule: no per-boot limit). `ACPM_MFD_CODEC_MAX_ON` has no other user in the merged tree |
| `include/soc/samsung/exynos9810-abox-a2.h` (3 hunks) | int8's bounded-section API vs A5's ABOX service API (state, client callbacks rx/failed/started, IPC, SFR, PCM map, firmware read) | both side by side, includes and stubs merged |
| `drivers/soc/samsung/exynos9810-audio-a3.c` | A5 refactored the end-of-boot path (`a3_end()`, `a3_fail_trial()`, the exported `exynos9810_audio_a3_end_trial()`); int8 r2 replaced the errno-based `a3_dcvdd_failed()` with the outcome-based `a3_dcvdd_result()` | A5's end path plus int8's `a3_dcvdd_result()` (which calls `a3_fail_trial()`). A5's `exynos9810_audio_a3_codec_force_off()` (`:220`) moved to int8's outcome API: it returns 0 only for a confirmed off (`ACPM_MFD_RAIL_OK`) and an error otherwise. Its callers (A4a, A5 fail-closed) end the boot on nonzero |

`exynos9810-abox-a2.c` auto-merged without textual conflicts, but the semantics conflict: int8's
no-deadline gate (daily DTBs) kept the ABOX off, while A5 needs the ABOX service. Resolved in
section 2.

Everything else (A4a, abox-a5, star-a5, extcon-madera, madera codec/MFD tables,
`cs47l92-tables.c`) merged unchanged. Guards kept on both sides: int8's LDO34 precheck,
read-back, 20 ms off->on, verified off, unsafe latch, shutdown close, outcome classification,
`-EAGAIN`/`-EBUSY` semantics and bounds; A5's HPOUT2 cap, speaker gate (amps unbound, UAIF1
refused), audio-only quarantine, service IPC allow-list, SFR allow-list, PCM windows and
`failed`/`started` callbacks; A2's SysMMU containment, fault sink and final stops.

## 2. LDO34, backoff and the no-deadline gate (6b1012e28)

### 2.1 The card keeps the codec powered (LDO34 backoff, `-EAGAIN`)

The card's `a5_late_probe()` takes one runtime-PM reference on madera for the rest of the
boot. That is one LDO34 "on"; the codec never suspends while the card is up, and DCVDD goes off
at shutdown (A3 path). A trial boot makes 4 "on" requests (madera probe 2, A3 check 1, card 1),
far below the 60-per-minute burst, so the backoff cannot refuse it in practice. To keep the rule
for the edge case:

- `-EBUSY` (backoff refusal, nothing sent) and `-EAGAIN` (a transient ACPM failure with the
  rail confirmed off; int8 r2 semantics) come back from `pm_runtime_resume_and_get()`. Neither
  latches `runtime_error`. `a5_late_probe()` records the error (`star-a5.c:1123`), and
  `a5_register()` retries the registration every 10 s with no give-up (`:1752`), instead of
  failing the card for the boot. Nothing of the card stays registered after a failed attempt
  (ASoC unwinds, `a5_card_remove()` drops the hold).
- `-EPERM` (policy: register state not the 4.9 one), `-ESHUTDOWN` and the unsafe latch keep
  failing as before.
- The card's quarantine (`a5_fail_closed()`: mute, outputs off, codec quarantined, then
  `exynos9810_audio_a3_codec_force_off()`) ends the boot **only** if the LDO34 off cannot be
  confirmed. The forced off is the transport's bounded, verified off, and only an unconfirmed
  off (the unsafe latch) returns nonzero. Otherwise audio stays blocked for the boot and the
  phone keeps running (A5's Sol R2 S1 policy, unchanged).

### 2.2 The A5 service under the no-deadline gate

A5 starts the ABOX service only after the A2 boots pass, as boot N+1 in the pinned A2 worker,
and the card registers only after the A3 codec check passes. So a daily DTB with a card needs
both bring-up checks. Changes in `exynos9810-abox-a2.c`:

- **Gate** (`:593`): no `samsung,abox-a2-deadline-ms` = the no-deadline gate (int8). New: with
  `samsung,abox-a2-selftest-ms` it times the A2 boots that the A5 service requires (range-checked
  as before); without it nothing boots the ABOX (int8 behaviour). With a deadline, nothing
  changed.
- **ABOX probe** (`:2658`): under the no-deadline gate only with that time **and**
  `samsung,abox-a2-service`; otherwise `-ENODEV` as int8.
- **Bounds** (int8 r2/r3 `exynos9810_abox_a2_bound_*`, all no-ops with the trial deadline):

| Section | Bound | Where |
|---|---|---|
| A2 bring-up after the firmware load: SysMMU on, the A2 boots with their pd-aud cycles, the service boot | 90 s | `:1880` .. `:2016` |
| every A5 service call: IPC (`:2471`), SFR read (`:2519`), SFR update (`:2544`), PCM map (`:2582`), unmap (`:2604`), SRAM read (`:2634`) | 1 s each, under `svc_mutex` | |
| the service stop at shutdown | 5 s | `:2805` |
| abox-a5's direct CMU_AUD / AUD pinctrl (0x17c60000) sections: UAIF startup (bclk on, pins muxed), shutdown, hw_params (AUDIF/bclk rates), SIFS bus clock | 2 s each, own mutex, innermost | `abox-a5.c:2435`, `:2466`, `:2595`, `:2644`, `:2732` |

  The firmware load (ueventd, up to the 60 s user-helper timeout) is outside the bring-up
  bound, so a slow `/vendor` cannot trip it.
- **Pinned callers** (`:439`). The A2 worker pins itself (`migrate_disable()`) for the whole
  bring-up, and the SysMMU runtime resume it triggers reaches int8's SysMMU bound. int8's
  `bound_begin()` took the CPU-hotplug read lock, which a pinned task must never take: an
  offline of its own CPU holds the write lock and waits for the pinned task, which is the A2 fix
  round 4 audit. `bound_begin()` now detects `current->migration_disabled`, keeps the caller's
  pin and takes no hotplug lock. The target CPU is chosen without the lock; a concurrent offline
  of exactly that CPU can only make that one bound fail open (no false stop), and the
  hard-lockup detector stays as the second layer.
- The ABOX GIC hard-IRQ handler (SRAM mailbox reads) cannot be bounded by a work item. A stall
  there takes the hard-lockup detector (`hardlockup_panic` = 1).

## 3. Logging (int8 loglimit rule, 6b1012e28)

Routine per-event lines: the first N at info, then debug with an hourly count. Failures and
refusals are never limited.

| Lines | N |
|---|---|
| abox-a5: `RDMAn/WDMAn ... total ... period` (PCM hw_params; errors always), `SIFSn capture count`, `AUDIF a -> b Hz` (errors always), `UAIFn pins muxed (I2S), bclk on`, `UAIFn pins idle, bclk off`, `UAIFn P/C: ... bclk ...` (errors always) | 64 (one limiter) |
| star-a5: `UAIF0 P/C: ... FLL2 ref` | 64 |
| star-a5: `HPDET ... ohms: jack in/out`, `MICDET: headset mic present/absent` | 32 |
| extcon-madera (`MX_INFO`, `extcon-madera.c:71`): `Extcon report`, clamp, mode, `MICDET_ADCVAL`, `MICDET`, `HPDET read/handler/Status/Repeat`, moisture start, `MICD_OVD` enable/disable, `Mic button detected/released`, `MICDET IRQ`, `Repeat MICDET`, `jackdet IRQ` | 64 |

Not limited: every A2/A5 refusal and failure, `headphone output not restored: detection
stopped`, IPC not acked (already `_ratelimited` warn), probe lines. IPC acks log nothing.
Compared with A5b, extcon-madera's changes are logging only (diffed against c50e764d6).

## 4. DT

Trial `exynos9810-crownlte-romram-v23a-int10.dts` = int9 trial + `audio-a4.dtsi` (A4a node
**disabled**) + `audio-a5.dtsi` + `audio-a5b.dtsi` + the A5b timings (A3 20 s, A2 25 s plus
the service boot, A5 self-test 90 s). Checked on the flattened DTBs: int10 trial - int9 trial =
A5b trial DTB - A3 trial DTB, exactly the same 101 properties (phandles resolved). The A5b
trial DTB built from this tree is byte-identical to the one in audio-a5b.md (f8d01a18). The int9
DTBs and the A3 DTB rebuild unchanged.

Daily `exynos9810-crownlte-int10.dts` = int9 daily + the same delta, with these differences:
- **On** (bring-up prerequisites of the card, not optional diagnostics):
  - the A2 boots at 25 s (`samsung,abox-a2-selftest-ms` on the gate; no deadline, so the
    no-deadline gate with the bounds of section 2.2);
  - the ABOX node enabled (int8's daily DTB disabled it);
  - the A3 codec check at 20 s.
- **Off:** the A5 self-test (a read-only report; `samsung,audio-a5-selftest-ms` is optional
  since this integration, `star-a5.c:1807`, and missing it logs `A5 self-test not armed`).
  Every int7/int8/int9 diagnostic stays off as before.

Checked: int10 daily - int9 daily = the A5b delta + `abox@17c50000 status okay` - the A5
self-test property; nothing else.

Both DTBs: 36 dtc warnings, the same set as int7 to int9.

## 5. Config: `arch/arm64/configs/crownlte-int10.config`

`crownlte-int8.config` (= int9, unchanged) + the new `crownlte_audio_a5b.fragment` (the
A4a/A5/A5b delta over A3; the audio branches carried only full configs), then olddefconfig.
Checked with comm: its new `CONFIG_` lines are exactly `crownlte-audio-a5b.config` -
`crownlte-audio-a3.config`, and no int9 line is lost or changed. The fragment also pins
`SND_DRIVERS`, `SND_PCI` and `SND_SPI` off, as A5b had them. Diff vs int9:

```
+CONFIG_EXYNOS9810_AUDIO_A4A=y      (built; DT node disabled)
+CONFIG_SOUND=y +CONFIG_SND=y +CONFIG_SND_SOC=y +CONFIG_SND_SOC_SAMSUNG=y
+CONFIG_SND_SOC_SAMSUNG_CROWNLTE_A5=y +CONFIG_SND_SOC_CS47L92=y +CONFIG_SND_SOC_MADERA=y
+CONFIG_SND_SOC_WM_ADSP=y +CONFIG_FW_CS_DSP=y +CONFIG_SND_SOC_COMPRESS=y +CONFIG_SND_COMPRESS_OFFLOAD=y
+CONFIG_SND_PCM=y +CONFIG_SND_TIMER=y +CONFIG_SND_PCM_TIMER=y +CONFIG_SND_DMAENGINE_PCM=y
+CONFIG_SND_SOC_GENERIC_DMAENGINE_PCM=y +CONFIG_SND_SOC_I2C_AND_SPI=y +CONFIG_REGMAP_I2C=y
+CONFIG_SND_JACK=y +CONFIG_SND_JACK_INPUT_DEV=y +CONFIG_SND_PROC_FS=y +CONFIG_SND_VERBOSE_PROCFS=y
+CONFIG_SND_SUPPORT_OLD_API=y +CONFIG_SND_CTL_FAST_LOOKUP=y +CONFIG_SND_HDA_PREALLOC_SIZE=64
+CONFIG_REGULATOR_ARIZONA_MICSUPP=y +CONFIG_EXTCON=y +CONFIG_EXTCON_MADERA=y
+CONFIG_EXTCON_MADERA_INPUT_EVENT=y +CONFIG_XARRAY_MULTI=y
```

No MAX98512 driver (amps stay unbound until A6); `I2C_CHARDEV`, `SPI_SPIDEV` and
`EXYNOS9810_AUDIO_A1` off.

## 6. Ramdisk: build-37

build-37 (romram-adb-audio, 8c6bdaee) vs build-36 (4d68ab5e):
- identical PID1 binary (`init` cc484884), identical `init.c`, `romram.h` and templates;
- the same vendor manifest (31177ce4) and shub pins (lhd, lhd.conf: 583e53a0);
- the efs-ro list keeps all 28 build-36 lines and adds `maxim/` (0770) with `rdc_cal`,
  `rdc_cal_r` and `temp_cal` (0660, audioserver:audio, read-only), so 24 files instead of 21;
- `gen_payload.py` adds only the `AUDIO_A5` build-time checks (the maxim entries; the audio HAL,
  mixer paths and firmware present on the vendor image).

Nothing that int9 (S2/S3, efs calibration, Yama, trusted lhd) relies on is missing. The expected
line changes to `crownlte-romram: efs-ro: 24 files, sha ok`.

## 7. Build and tests

- **Full Image** (fresh `/mnt/ssd/int10/out`, `crownlte-int10.config`, merge tree): 73 warnings,
  all in `bcmdhd_101_16`, the same as int7-int9. `GUARD drivers/sensorhub (s2)` ran. After the
  integration commit, the incremental rebuild has 0 warnings and a further `make Image` compiles
  nothing.
- **W=1** (forced recompile) on every C file int10 changes relative to int9 (`extcon-madera.c`,
  `cs47l92-tables.c`, `exynos9810-abox-a2.c`, `exynos9810-audio-a3.c`,
  `exynos9810-audio-a4a.c`, `sound/soc/codecs/madera.c`, `abox-a5.c`, `star-a5.c`): 0
  warnings, 0 errors.
- `scripts/crownlte-shub-guard.sh s2 drivers/sensorhub`: PASS.
- **Host tests**, all exit 0:

| Test | Result |
|---|---|
| `shub-tlf-test.sh` (S2 + int8) | 84 PASS, 0 failures |
| `e9810-eint-test.sh` (S3) | 102 checks, 0 failed |
| `shub-s3-model.sh` (S3) | 4 PASS |
| `loglimit-test.sh` | PASS |
| `rail-outcome-test.sh` | PASS (864 cases) |
| `/mnt/ssd/a5b/r2_model.py` (A5b, standalone) | R2: 15497 interleavings, 0 stalled/orphaned |
| `/mnt/ssd/a5b/r3_model.py` (A5b, standalone) | R3: 34267 end states, 0 stall, 0 orphan, 0 early timeout |

  The two A5b models do not read the tree. They still apply, because int10's extcon-madera
  changes are logging only.

## 8. Artifacts

| File | sha256 |
|---|---|
| `/mnt/ssd/int10/ko/arch/arm64/boot/Image` (tree 4fc4ec902) | c695f6bfde656a8197d6ec5ce3fb6878ac02138021f92eb87183113581a546e8 |
| `.../exynos9810-crownlte-romram-v23a-int10.dtb` (trial, packed) | 0bbee264b135f2d84aa69f1798bcb16e30a3d1b9850021cce7795621496085ec |
| `.../exynos9810-crownlte-int10.dtb` (daily, not packed) | 134f46d488bc4e867b4df5dfdf8a81d2c9d9d39e6ee8303bd437cd59e7fd2d05 |
| `arch/arm64/configs/crownlte-int10.config` | c81676b4ee6a04332797279e707fdf6137f71d467b38e8d9a6843c455856f908 |
| `rom-ram/pack-romram-int10/recovery.img` (68149248 bytes, 0600; loader 73e88a74) | b527c30f27324ff6d2c1b75909adfc68b58bfe75b3f66ddc16054a8d64762a66 |
| `rom-ram/pack-romram-int10/manifest.json` (0600) | 960c56d2adf69736e0bf64fda9334177cbac15ed0487ca85f55238c7620820c5 |

Pack: `/mnt/ssd/int10/pack-int10.sh` runs `rom-ram/src/pack-rom-ram.py
rom-ram/pack-romram-int10 0bbee264...` with `KO=/mnt/ssd/int10/ko`, shim bbea9590b,
**ramdisk build-37** (8c6bdaee), parent a8198be0 and restore RECOVERY 8763860c. Copied to
`C:\Users\Patrick\tools\trial-romram-20261104\int10\` with PROVENANCE.txt (sha256 verified).
Device data inside: never publish.

## 9. Combined PASS checklist (trial DTB, ROM-RAM build-37, no headset)

Timeline:

| Time | Event |
|---|---|
| ~2-5 s | madera probe, MICVDD 3.0 V |
| 20 s | A3 codec check |
| ~21 s | card registered |
| 25 s | A2 boots |
| ~40 s | service RUNNING |
| 40 s | BT self-test |
| 60 s | perf report |
| 86 s | MCT report |
| 90 s | A5 self-test |
| 95-109 s | int7 self-tests |
| 150 s | shub report |
| 600 s | PID1 restart (build-37); finish the checks by ~570 s |
| 700 s | A2 deadline |

**int9 checklist** (integration-9.md section 8: int8's int7 + C2-off checks, policy line
`codec_rail=1 shub_rail=1`, S2 and S3 lines). Changed against int9:
- `audio selftest A3: PASS ...` now at ~20 s, and `ldo34_on=3` at that point (madera 2 + A3 1;
  the card's "on" comes after it);
- `audio selftest A2: PASS ...` at 25-60 s;
- `efs-ro: 24 files, sha ok`;
- `rail_stats`: `codec LDO34: on 4` (madera 2, A3 1, card 1), `off 3`, failed 0, backoff 0,
  refused 0, unconfirmed 0, closed 0 (the card keeps the codec on).

**A5/A5b** (audio-a5.md 8, audio-a5b.md 5/8):

```
audio A5: Star-Madera card waits for the A3 PASS; self-test at >= 90000 ms
audio A5: card "Star-Madera" registered at ~21000 ms (A3 passed, ABOX service pending: PCM opens refused until it runs)
audio A5: HPOUT2 cap 0x30 (-40 dB) and mixer input cap 0 dB in place and verified (<n> field(s) brought down), HPOUT1/HPOUT3/SPKDAT1 gated
audio A5: MICBIAS1 1.8 V, MICBIAS2 2.8 V soft start, no bypass (4.9 values)
audio A5: accessory detection (extcon-madera): running (0)
audio selftest A2: PASS boots=2 ... faults=0 ...
audio selftest A2: A5 service: ABOX firmware CRL0 running after <n> ms (state 2); DSP kept running until shutdown or the watchdog deadline
audio A5: ABOX service running: register cache synced, config replayed (attempt 1), PCM opens allowed ...
audio A5: firmware component <id> "<name>": <n>/<m> controls on the card ...   (ERAP info, OEM, Speech, PCM ext)
audio selftest A5: PASS amp=unbound links=25 missing_ctls=5 speaker_routes_dropped=<n> pcm_mismatch=0 unexpected_missing=0 fw_components=<c> fw_ctls=<m> hpout2_cap=0x30 over_cap=0 clamped=0 ... capture_paths=5/5 accdet=running jack=out mic=no
```

adb:
- `/proc/asound/cards` card 0 "Star-Madera"; `/proc/asound/pcm` 00..15 as audio-a5.md
  section 5; `ls /dev/snd`.
- `cat /sys/devices/platform/17c50000.abox/a5_service`: `running (...) ipc_fail=0`.
- `cat /sys/class/extcon/extcon*/name` lists madera-extcon; `getevent -lp` shows
  SW_HEADPHONE_INSERT/SW_MICROPHONE_INSERT and the keys;
  `cat /sys/class/audio/earjack/state` = 0.
- audioserver restarts stop by ~21 s; `dumpsys media.audio_flinger` lists the primary
  module.
- `tinymix "HPOUT2 Digital Volume"` <= 48; `speaker_routes_dropped` counted, no sound.

**Absent:** `HPOUT2 cap / output gate not verified`, `codec power cut`, `audio blocked`,
`abox-service` failure, `IPC ... not acked` (beyond the transient attempt that start_work
retries), `pcm NN MISMATCH`, any `bounded pd-aud access` line (trial gate), `off NOT
confirmed`, `card registration: codec power-up refused transiently`, WARN/BUG/lockdep.

**Headset test plan** (owner present, headset held away from the ears; audio-a5b.md section 8):
1. Insert: `HPDET <ohms> ... jack in`, `MICDET: headset mic present`; getevent
   SW_HEADPHONE_INSERT 1 (SW_MICROPHONE_INSERT 1 for a 4-pole); `earjack/state` 1;
   `dumpsys audio` AUDIO_DEVICE_OUT_WIRED_HEADSET; no `cap check failed`.
2. Media from an app: audible at the capped level, never louder than the A4a tone;
   `tinymix "HPOUT2L Impedance Volume"` <= 48.
3. Buttons: play/pause (KEY_MEDIA), volume; `earjack/key_state` 1 while held.
4. Recorder app with the headset mic, and with the headset out (main mic, DMIC1): signal;
   `tinycap` on pcm 9.
5. Remove: SW_HEADPHONE_INSERT 0; the route falls back to the speaker (refused, silent).
6. A 3-pole headphone: no MICDET present. A short (<= 2 ohm): HPOUT2 stays off.
After 64 plug/button events the extcon lines go to debug, and an hourly
`crownlte: extcon-madera detection lines: N since boot` appears instead (section 3).

**Daily DTB** (not packed; its first boot is a trial):
- `audio A2 gate open (no-deadline gate): ...; A2 boots for the A5 service at the bring-up
  time, bounded`;
- the A2 boots and service lines as above;
- `audio A5: A5 self-test not armed`;
- no `audio selftest A5:` line, no deadline;
- the boot survives past 700 s.

## 10. Failure signatures (new in int10)

audio-a5.md 9 and audio-a5b.md, int9's and int8's tables apply. New:

| Log | Meaning |
|---|---|
| `audio selftest A2: bounded pd-aud access "A2 bring-up (boots + A5 service boot)" on CPU<n> not finished after 90000 ms` | daily: a pd-aud stall in the bring-up; boot ends (final stop) |
| `... "A5 service IPC|SFR read|SFR update|PCM map|PCM unmap|SRAM read" ... after 1000 ms` | daily: a service call stalled |
| `... "A5 UAIF startup|shutdown|hw_params" / "A5 SIFS" ... after 2000 ms` | daily: a CMU_AUD / AUD pinctrl access stalled |
| `audio A5: card registration: codec power-up refused transiently (-16/-11): retry in 10000 ms` | the card's codec "on" was refused by the LDO34 backoff or failed transiently; retried |
| `audio A2: no-deadline gate without the A5 service bring-up ...: ABOX stays off` | a daily DTB without the A2 time or without `samsung,abox-a2-service`: no card |

## 11. Risks

- R1: A4/A5/A5b never ran on hardware. int10 is their first combination with int9 (sensor hub
  S2/S3 on its own SPI, S3's EINT wake/filters) and int8's changes.
- R2: the daily DTB runs the A2 boots (two DSP boots with a pd-aud cycle, then the service
  boot) and the A3 codec check at every boot, without a deadline. A stalled pd-aud access ends
  the boot only through the bounds (90 s bring-up, 1-5 s per section), not through a deadline.
  The bounds' false-trip margin: the bring-up excludes the firmware load, and each section
  bound covers only register/clock work.
- R3: a pinned bound (the A2 worker) chooses its timeout CPU without the hotplug lock. A
  concurrent offline of exactly that CPU leaves that one bound unarmed (fails open), and the
  hard-lockup detector remains as the second layer.
- R4: the ABOX GIC hard-IRQ path is bounded only by the hard-lockup detector.
- R5: with the service running, A2 refuses system suspend for the whole boot (A5-1). Every
  Android autosuspend attempt fails with a warn line, at most every backoff interval of
  Android's suspend service. 6.12 has no working deep sleep yet anyway (suspend track).
- R6: the card holds the codec on for the boot (one LDO34 on): power cost only (A5-4); int8's
  backoff replaces A5's budget of 7.
- R7: A5b moved A3 to 20 s and A2 to 25 s. A2's firmware request waits for ueventd (60 s
  user-helper timeout): if `/vendor` is not readable by ~85 s, A2 fails cleanly (no service,
  card registered, opens refused; B5).
- R8: amps stay unbound; any speaker route is refused and counted (A5 R1).
- R9: int9's open items stand: the plain-Lineage sensor trust chain, Yama scope 2, no real
  suspend.
- R10: the ramdisk (build-37) contains device data (calibration, MACs, the maxim speaker
  calibration): the pack is 0600 on gekko and must never be published.
