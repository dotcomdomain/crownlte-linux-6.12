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
029bf4e63 Documentation: crownlte integration-10
6b51c18cd crownlte audio: int10 r1: system suspend with the A5 service; A3 retry; bounds   (Sol R1, section 12)
477f3a0df arm64: dts: crownlte integration-10 trial: one audio suspend/resume cycle at 130 s
30ffe9023 Documentation: crownlte integration-10 r1 (Sol R1: system suspend with the A5 service)
fd866d049 crownlte audio: int10 r2: opens wait for the ABOX; the PM trial waits for the client   (Sol R2, section 12.10)
8c784171b Documentation: crownlte integration-10 r2 (Sol R2: opens wait for the ABOX, trial waits for the client)
d13f28959 crownlte audio: int10 r3: the PM trial never holds the freezer   (Sol R3, section 12.11)
(this doc update)
```

**int10 r1** (Sol R1 on 029bf4e63: CHANGES, 1 blocker, 1 should, 2 nits) is section 12: system
suspend with the A5 service running (R1-S1), A3 retry with a backoff and a card that waits
(R1-S2), a bound for the A2 worker's first reads (R1-S3), bounds armed by an IPI on the target
CPU (R1-S4). Build only, no phone.

**int10 r2** (Sol R2 on 30ffe9023: R1-S2/S3/S4 resolved, R1-S1 open via two items) is section
12.10: PCM opens and UAIF startups wait (bounded, interruptible) for the ABOX to be usable
instead of failing during a resume or before the first service start (R2-S1), and the PM
trial passes only once the client synced and replayed (R2-S2).

**int10 r3** (Sol R3 on 8c784171b: R1-S1, R2-S1, R2-S2 resolved; one trial-only nit) is section
12.11: the PM trial runs as short re-armed steps instead of polling inside one item of the
freezable workqueue, and a real suspend in between invalidates it.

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
- **Pinned callers** (`:439`; superseded in r1 by the IPI arming, section 12.6). The A2 worker pins itself (`migrate_disable()`) for the whole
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

**r1:** the trial DTB adds exactly one property, `samsung,abox-a2-pm-test-ms = <130000>` on
`/soc@0/abox@17c50000` (phandle-aware delta against the int10 trial DTB: 1 property, nothing
else). The daily DTB is byte-identical to int10's (134f46d4): no trial there. 36 warnings each.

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

**r1** (tree 477f3a0df):
- Incremental `make Image` after the r1 changes: 0 warnings; after the commit, a further
  `make Image` compiles nothing. Config unchanged (c81676b4).
- W=1, forced recompile, on every changed C file and every includer of the changed headers
  (`exynos-iommu.c`, `exynos9810-abox-a2.c`, `exynos9810-audio-a3.c`, `exynos9810-audio-a4a.c`,
  `abox-a5.c`, `star-a5.c`): 0 warnings, 0 errors.
- `crownlte-shub-guard.sh s2`: rc 0. Every host test above: same results (shub-tlf 84 PASS,
  e9810-eint 102/0, shub-s3-model PASS, loglimit PASS, rail-outcome 864/0, A5b r2 15497/0,
  r3 34267/0).
- **New:** `tools/testing/crownlte/audio-pm-model.py` (section 12.7): PASS, 3530 states, 18 final
  states, every interleaving of two suspend/resume cycles with a PCM open, a UAIF startup, the
  resume boot (success and failure), start_work and a firmware fault. Its four mutations are
  each caught: `no-open-recheck` and `no-uaif-recheck` (I1: DSP stopped with an open
  stream/UAIF), `commit-after-suspended` (I2: svc_up while SUSPENDED), `busy-no-restore` (I4:
  the client never comes back up).

**r2** (tree fd866d049): incremental Image 0 warnings, a further `make Image` compiles nothing; W=1 (forced) 0/0 on the same six files; guard rc 0; every host test as in r1; `audio-pm-model.py` PASS (23178 states, 222 final states) with all six mutations caught; A5b r2/r3 models PASS.

## 8. Artifacts

| File | sha256 |
|---|---|
| `/mnt/ssd/int10/ko/arch/arm64/boot/Image` (tree 4fc4ec902) | c695f6bfde656a8197d6ec5ce3fb6878ac02138021f92eb87183113581a546e8 |
| `.../exynos9810-crownlte-romram-v23a-int10.dtb` (trial, packed) | 0bbee264b135f2d84aa69f1798bcb16e30a3d1b9850021cce7795621496085ec |
| `.../exynos9810-crownlte-int10.dtb` (daily, not packed) | 134f46d488bc4e867b4df5dfdf8a81d2c9d9d39e6ee8303bd437cd59e7fd2d05 |
| `arch/arm64/configs/crownlte-int10.config` | c81676b4ee6a04332797279e707fdf6137f71d467b38e8d9a6843c455856f908 |
| `rom-ram/pack-romram-int10/recovery.img` (68149248 bytes, 0600; loader 73e88a74) | b527c30f27324ff6d2c1b75909adfc68b58bfe75b3f66ddc16054a8d64762a66 |
| `rom-ram/pack-romram-int10/manifest.json` (0600) | 960c56d2adf69736e0bf64fda9334177cbac15ed0487ca85f55238c7620820c5 |

**r1** (`/mnt/ssd/int10/ko-r1`, tree 477f3a0df):

| File | sha256 |
|---|---|
| `Image` | 731faf0d0c2131000ea613e79e40d24e85177b2828efd4d18dcd78b58d064a45 |
| `exynos9810-crownlte-romram-v23a-int10.dtb` (trial, packed) | 89981283003ed316ea9da63803a7fc23a1c20c6a8e2bb0ccf061e73789210db9 |
| `exynos9810-crownlte-int10.dtb` (daily, not packed; = int10) | 134f46d488bc4e867b4df5dfdf8a81d2c9d9d39e6ee8303bd437cd59e7fd2d05 |
| `config` (= int10) | c81676b4ee6a04332797279e707fdf6137f71d467b38e8d9a6843c455856f908 |
| `rom-ram/pack-romram-int10-r1/recovery.img` (0600) | d14809ccdc43877a026f649679af566c38ef85b4fb8e9b326e4718619963fdec (68149248 bytes; loader 53d42c5b) |
| `rom-ram/pack-romram-int10-r1/manifest.json` (0600) | a341089536e8bbd647c5483c7d7ae780e299ac6a224946df41611ad621004e4f |

**r2** (`/mnt/ssd/int10/ko-r2`, tree fd866d049): Image 8feb637124e74031c4310e65d72bde907283fce35fb2054bb12e1da16054e79a; trial DTB 89981283, daily DTB 134f46d4 and config c81676b4 unchanged (rebuilt, identical); `rom-ram/pack-romram-int10-r2/recovery.img` (68149248 bytes, 0600; loader 895854f4) bb4d7ce50163b0d0fc0bf75eef63b9f39e71baff15b5626f7f86e4a3d00e2f4f, `manifest.json` (0600) 7566ebc1ff6b9c681141f5a68e6a6b6ea6f3b4b3c9c75d7845559d088e5df7a8. `/mnt/ssd/int10/pack-int10-r2.sh` (the r1 script with `ko-r2`, `pack-romram-int10-r2`); copied to `C:\Users\Patrick\tools\trial-romram-20261104\int10-r2\` with PROVENANCE.txt (sha256 verified); `...\int10-r1\recovery.img` deleted after that.

`/mnt/ssd/int10/pack-int10-r1.sh` (= the int10 script with `KO=ko-r1`, the r1 DTB and
`pack-romram-int10-r1`; same shim, ramdisk build-37, parent and restore). Copied to
`C:\Users\Patrick\tools\trial-romram-20261104\int10-r1\` with PROVENANCE.txt (sha256
verified); `...\int10\recovery.img` deleted after that.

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
| 130 s | r1: one audio suspend/resume cycle (A2 PM trial) |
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

**r1, the audio suspend/resume cycle at 130 s** (section 12.5):

```
audio selftest PM: one audio suspend/resume cycle armed at ~130000 ms (once the service runs)     (probe)
audio selftest PM: one audio suspend/resume cycle (service running, 0 cycles so far)
abox: audio A5: system suspend: service suspended, DSP stopped (clean), ABOX IRQ off
audio selftest A2: boot 3: pd-aud cycle step 1 / step 2 ... pd-aud off (AUD_STATUS=0x0 ...)
audio selftest PM: suspended: DSP off, pd-aud off (confirmed), pd-aud power proven
audio selftest A2: boot 3: pd-aud cycle step 3 ... pd-aud on ... step 4: ABOX SysMMU programmed again
audio selftest A2: A5 service: boot 4: pd-aud power-cycled since the last DSP start: no extra cycle
Calliope is ready to sing (version:CRL0) ... ABOX_RESUME ipc acked
audio A5: ABOX service running again after system resume (boot 4, <n> ms since the suspend began, pd-aud off over the sleep)
audio A5: ABOX service running: register cache synced, config replayed (attempt 1), PCM opens allowed   (second time)
audio selftest PM: PASS cycle_ms=<n> state=running client_ready_ms=<n> client=1 pd_off=confirmed stop=clean ipc_fail_delta=0 suspends=1 resumed=1
```

adb: `cat /sys/devices/platform/17c50000.abox/audio_pm` = `suspends=1 resumed=1 refused_busy=0
refused_state=0 stop_dirty=0 pd_kept_on=0 failed=0 pd_cycles=3 last=resumed: service running
trial=PASS ...`; `a5_service` `running`; `/proc/asound/cards` unchanged; `tinymix` reads of
the firmware controls still work after the cycle. If `audio selftest PM:
SKIP` appears, a stream was open at 130 s (rerun without audio activity).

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
| `audio A5: system suspend refused: a PCM stream or UAIF is open ...` | r1: 4.9 behaviour; the PM core retries (counted `refused_busy`) |
| `audio A5: system suspend refused: A2 bring-up ... pending or running` / `service boot after the last resume not finished` | r1: early boot or a resume boot in flight; transient |
| `audio A5: system suspend refused: SysMMU fault state or pd-aud lost (the boot is ending)` | r1: the A2 final stop is already under way |
| `audio A5: system suspend: ..., DSP off confirmed but no SUSPEND ack or no WFI` | r1: stop not clean (`stop_dirty`); the resume boot starts from a fresh pd-aud anyway |
| `audio A5: pd-aud stays on over this suspend (<why>, <n>)` | r1: the noirq off was refused or not confirmed (powered on again at once); the resume boot runs the A2c cycle first |
| `audio A5: ABOX service not back after system resume (<why>): audio-only quarantine ...` + star-a5 `ABOX service failed at a system resume: fail closed: muting, codec power cut, audio blocked for this boot` | r1: resume boot failed; the phone keeps running and suspending, audio is off for the boot |
| `audio selftest A2: bounded pd-aud access "A5 service stop at system suspend|pd-aud off at suspend_noirq|pd-aud on at resume_noirq|A5 service boot after system resume|A2 first reads inside pd-aud ..."` | r1: the new bounds (5 s / 5 s / 5 s / 30 s / 1 s) |
| `audio selftest A3: FAIL ... attempt=<n> fails: <x> (retry in <ms> ms)` / `(permanent: no retry)` | r1 S2: a recoverable A3 failure retried with a backoff / a permanent one |
| `audio A5: open: ABOX not usable within 40000 ms (service running|not running, start <err>): -ETIMEDOUT` | r2: an open waited its full bound (resume boot or the sync/replay did not finish) |
| `audio selftest PM: FAIL ... fails: client not usable: register sync / replay failing|still pending` / `client failed or audio quarantined after the resume` | r2: the trial's client readiness check |
| `audio selftest PM: INVALID trial invalidated: real suspend intervened (...)` | r3: a real system suspend ran the ABOX .suspend during the trial; no verdict (rerun with the screen on / a wakelock) |
| `audio selftest PM: FAIL ... fails: resume boot not finished within its bound` | r3: the trial's resume-boot wait (35 s) expired |
| `audio A5: card waits for the A3 PASS (<n> ms so far, polled every 10000 ms)` | r1 S2: A3 still retrying after 600 s; the card keeps waiting |

## 11. Risks

- R1: A4/A5/A5b never ran on hardware. int10 is their first combination with int9 (sensor hub
  S2/S3 on its own SPI, S3's EINT wake/filters) and int8's changes.
- R2: the daily DTB runs the A2 boots (two DSP boots with a pd-aud cycle, then the service
  boot) and the A3 codec check at every boot, without a deadline. A stalled pd-aud access ends
  the boot only through the bounds (90 s bring-up, 1-5 s per section), not through a deadline.
  The bounds' false-trip margin: the bring-up excludes the firmware load, and each section
  bound covers only register/clock work.
- R3 (r1: resolved, Sol R1-S4): bounds are armed by an IPI on the target CPU (section 12.6), so
  an offline of that CPU migrates the timer; no caller takes the hotplug lock.
- R4: the ABOX GIC hard-IRQ path is bounded only by the hard-lockup detector.
- R5 (r1: resolved, Sol R1-S1): system suspend works with the service (section 12). Open
  risks of the new path: it never ran on hardware; the pd-aud off now also happens in the noirq
  phase of every suspend (the A2c sequence, proven only between A2 boots); deep sleep itself is
  not working on 6.12 yet (suspend track), so on the phone it is s2idle first. The trial DTB
  runs one cycle through the same callbacks (section 12.5); a real `echo mem > /sys/power/state`
  is a separate, owner-run step.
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
- R11 (r1): the codec keeps DCVDD over a suspend (section 12.3): power cost only, as during
  run time. If the owner wants LDO34 off in sleep, that is a follow-up that must first move the
  card's codec hold to per-stream (A5 design change).
- R12 (r1, r2): the service boot after every resume takes ~1-6 s; an open in that time waits
  (r2, section 12.10; before r2 it failed with `-ENODEV`). 4.9 booted lazily at the first use,
  so its first open waited for the boot too (section 12.4).

## 12. int10 r1: system suspend with the A5 service (Sol R1)

### 12.1 What 4.9 does (references: `/root/crownlte-hid-kernel`)

| 4.9 | file:line |
|---|---|
| ABOX system sleep ops are no-ops (`abox_suspend`/`abox_resume`: "nothing to do") | `sound/soc/samsung/abox/abox.c:5660-5672` |
| `abox_pm_notifier()` at `PM_SUSPEND_PREPARE`: only if `abox_is_clearable()` (gear idle, not in call); `CALLIOPE_ENABLING` -> `NOTIFY_BAD`; clears CPU gear requests, flushes the IPC queue, then `pm_runtime_suspend()`; a refusal returns `NOTIFY_BAD` (suspend aborted) | `abox.c:5778-5803`, `:3253-3256` |
| an open PCM holds the ABOX runtime PM (soc-pcm runtime get of the platform components; the compress RDMA its own) | `sound/soc/soc-pcm.c:465-468`, `abox_rdma.c:584` |
| `abox_disable()`: `abox_cache_components()`, `abox_cpu_pm_ipc(false)` (ABOX_SUSPEND + PMU STANDBY WFI poll), `abox_request_dram_on(false)`, `abox_save_register()`, GPIO "idle", pad retention on, `clk_disable(cpu)`, ABOX GIC IRQ off; then runtime PM powers pd-aud off | `abox.c:5617-5644`, `:4837-4863`, `:4391`, `:4941` |
| pd-aud: genpd `samsung,exynos-pd` with `need_smc`: CAL power off/on + DTZPC save/restore SMC | `drivers/soc/samsung/cal-if/pmucal_local.c:42-44`, `:93-95` |
| `abox_enable()`: regcache sync, `abox_gic_init_gic()`, firmware download from the cached images, CPU power/enable, 10 s wakeup event; after BOOT_DONE: ABOX_RESUME and `abox_restore_data()` (rates, formats, ERAP, mode, sound type, `abox_restore_components()`) | `abox.c:5532-5615`, `:4419-4454`, `:4373`, `:4945` |
| re-boot is lazy: on the next runtime resume (first use), not at system resume | (runtime PM) |
| ABOX SysMMU: `sysmmu,no-suspend` -> `dev_pm_syscore_device()`: never system-suspended; translation only follows the master's runtime PM | `drivers/iommu/exynos-iommu.c:473-474` |
| madera: runtime PM ops only, no system sleep ops; DCVDD follows runtime PM; cs47l92 `idle_bias_off` | `drivers/mfd/madera-core.c:315-319`, `sound/soc/codecs/cs47l92.c:2038` |
| extcon-madera holds the codec's runtime PM while a mic headset is present; JD IRQs are wake sources | `drivers/extcon/extcon-madera.c:1971`, `:2045` |
| card: `snd_soc_pm_ops` | `sound/soc/samsung/star_madera.c:2006` |

### 12.2 int10 r1, phase by phase (`exynos9810-abox-a2.c`)

| Phase | What | Where |
|---|---|---|
| `.prepare` | `a2_pm_check(client = true)`: refused (`-EBUSY`, counted, warn line never limited) while the A2 bring-up work is pending/running, while the last resume boot is pending/running, in a SysMMU fault state / with pd-aud lost / the boot ending (`refused_state`), or while the client reports an open PCM substream or UAIF (`refused_busy`, 4.9 parity). Nothing changes. All before any device suspends. | `:3020`, `:3049` |
| `.suspend` | the same checks; the client commits (`abox-a5.c:2107`); `svc_mutex` taken (no svc call in flight), RUNNING -> SUSPENDED; if the DSP runs: `a2_stop()` bounded 5 s (`pm_bound`); ABOX IRQ off (`a2_irq_off()`, `:3059`); UNCONFIRMED -> service FAILED and the A2 rule (`a2_end_left_running()`, boot ends); OFF_DIRTY counted (`stop_dirty`, warn). Without the A2 SysMMU ever on: nothing to stop. | `:3070` |
| `.suspend_noirq` | `a2_pd_aud_down()` bounded 5 s (`:1730`): steps 1-2 of A2c; not confirmed (1) -> `a2_pd_aud_up(off_failed)` at once; refused/not confirmed: pd-aud stays on (`pd_kept_on`, error line); pd lost -> boot ends. Here and not in `.suspend` because the AUD pinctrl (`pinctrl@17c60000`, inside pd-aud) saves its registers in `suspend_late` (`pinctrl-samsung.c:1506`, `SET_LATE_SYSTEM_SLEEP_PM_OPS`). | `:3144` |
| `.resume_noirq` | `a2_pd_aud_up()` bounded 5 s (`:1815`): steps 3-4 of A2c, sets `pd_fresh`; before the AUD pinctrl restore in `resume_early`. Not confirmed on -> `pd_lost`, `a2_end_left_running()` at once (the wdt is still suspended there: `stop_petting` returns `-EIO`, so the diagnostic emergency restart runs synchronously, before the pinctrl touches the domain). | `:3180` |
| `.resume` | SUSPENDED -> PENDING (opens/svc calls still refused); the resume work queued on `system_freezable_wq` (gate CPU if online): it runs after the freezer thaws, i.e. after every device resumed (CL0 watchdog included). | `:3214` |
| resume work | pinned, bounded 30 s: `a2_service_start(last_boot + 1)` (`:1611`): wdt/restart/SysMMU checks (and `mmu_lost`), no extra cycle if `pd_fresh` (`:1634`), else the full A2c cycle; `a2_boot_start()`: GIC init, firmware download from the kept images (`:2189`: a running service keeps them), CPU on, "ready to sing", ABOX_RESUME; PENDING -> RUNNING, `started()`. Failure: service FAILED (`resume_failed`), the A2 rule only if the DSP may still run or pd-aud is lost. | `:3238` |
| client `started()` | `a5_start_work`: regcache sync (SFR writes that differ from the 4.9 defaults, svc allow-list), config IPCs (SIF rates/formats, ERAP, mode, sound type), VOL_FACTOR3, every waiting firmware control value (`a5_fw_pre_replay()`, `abox-a5.c:1544`), then `svc_up`: PCM/UAIF opens allowed again. A failed attempt: backoff 1 s doubling to 5 min, no give-up (`:2171`, `:2266`). | |
| card | `.suspend`/`.resume` = `snd_soc_suspend()`/`snd_soc_resume()` (as 4.9); `.resume` starts `a5_pm_check` (freezable, 500 ms poll, up to 60 s): service FAILED -> `a5_fail_closed()` (codec power cut, audio blocked; the boot ends only if the LDO34 off is not confirmed). | `star-a5.c:1833`, `:1983`, `:2004` |
| ABOX SysMMU | system sleep ops skip the A2 instance (`exynos_sysmmu_sys_suspend/resume`): never system-suspended (4.9 `sysmmu,no-suspend`); `pm_runtime_force_suspend()` would write the bypass disable. Every other SysMMU as before. | `exynos-iommu.c:1312`, `:1321` |

The same callbacks serve s2idle and deep sleep (`mem_sleep` either way; CPUs are online in both
noirq phases, so the bounds' IPIs and the restart work run). Without the service (A2-only
trial DTBs) the old rule stays: suspend refused once the SysMMU was turned on
(`a2_pm_suspend_legacy()`, `:2997`).

### 12.3 Every write

| Step | Writes (target) | Bounded by |
|---|---|---|
| client commit | none to hardware: `svc_up = false` (under `a->lock`), the abox-a5 regmap cache-only, `start_tries`/`sync_err` reset, `dirty` on every written firmware control (memory) | (no MMIO) |
| SUSPENDED | A2 memory only (`svc_state`, `svc_why`) | |
| `a2_stop()` | ABOX SRAM mailbox (ABOX_SUSPEND message at `tx`, `tx_ack = 1`; `tx_ack = 0` if not acked), ABOX GICD `SOFTINT` (SGI 1 to the DSP); PMU (always on) `ABOX_CPU_OPTION.ENABLE_CPU = 0`, `ABOX_CPU_CONFIGURATION.LOCAL_PWR_CFG = 0`; after STATUS reads off: ABOX SFR `SYSPOWER_CTRL = 0` | 5 s (`pm_bound`) |
| ABOX IRQ off | main GIC (irqchip) | |
| pd-aud off | SysMMU: none (IRQ masked via the main GIC, master clock enable/disable, INT_STATUS read); CAL: CMU_AUD save (reads), DTZPC save SMC (0x82000410 for SYSREG_AUD 0x17c10204), PMU `AUD_CONFIGURATION = 0` + STATUS wait | 5 s |
| pd-aud on | CAL: PMU `AUD_CONFIGURATION = 0xf` + wait, DTZPC restore SMC, CMU_AUD restore (writes); SysMMU: `CTRL 0x7`, `CFG`, `PT_BASE` (A2's page table), `FLUSH 0x1`, `CTRL 0x5`, readback; SysMMU IRQ unmasked | 5 s |
| resume boot | main GIC affinity of the ABOX IRQ; (if pd-aud stayed on: the pd-aud off/on above); ABOX IRQ unmasked; ABOX GIC: `GICC PRIMASK 0xff`, `GICD CTLR 0x3`, `GICD IPRIORITYR[0..39] 0x10101010`, `GICC CTLR 0x3`; SYSREG_AUD `MISC_CON = 0x1`; ABOX SRAM (firmware image, rest zeroed); A2's DRAM/IVA buffers (memory); SFR `SYSPOWER_CTRL = 1`; PMU `LOCAL_PWR_CFG = 1`, `ENABLE_CPU = 1`; IRQ handler: `GICC EOI/DEACTIVATE`, SRAM `rx_ack = 0`; ABOX_RESUME through the mailbox and `SOFTINT` | 30 s |
| client start | ABOX SFR registers of the A5 allow-list that differ from the 4.9 defaults (svc SFR update, 1 s each), config and firmware control IPCs (mailbox, 1 s each) | per call |
| card | `snd_soc_suspend/resume`: DAPM (no stream: nothing powers up), codec regcache marked dirty (no write); `a5_fail_closed()` only on a failed resume: codec mute + output enables off, codec quarantine, LDO34 off (ACPM, verified) | ACPM transport |

Nothing else: no pad retention (A2c never touches it; 4.9 `abox_pad_retention(true)`), no AUD
DVFS, no codec write on a successful cycle, no PMIC write.

### 12.4 Deviations from 4.9

- **Eager re-boot** at resume (4.9: lazily at the first use). The service is the A5 design (one
  long-running boot); the first PCM open after a resume would otherwise wait for a full boot. The
  boot runs after the thaw on the freezable workqueue, bounded.
- **pd-aud off in noirq** (4.9: by runtime PM before the system suspend starts). Same CAL
  sequence; the noirq phase is forced by the AUD pinctrl's late save/restore in 6.12.
- **No pad retention** (as A2c): the UAIF/DSIF pads float while pd-aud is off; the codec side is
  idle (no stream). The AUD pinctrl restores its registers in `resume_early`.
- **In-call / gear states** (4.9 `abox_is_clearable()` skips the runtime suspend in a call): no
  call path exists in this port (VSS/CALL DMAs refuse to open), so there is no such state.
- **Codec**: DCVDD stays on over the sleep (4.9: off only if nothing held the codec's runtime PM;
  here the card holds it for the boot, A5). A release per suspend would add two verified LDO34
  operations per cycle against the rate limit (60/60 s, then up to 5 min backoff: a burst of
  short suspends could leave the codec unpowered at resume), and the PM core's prepare-time
  runtime-PM reference makes a release inside the suspend depend on the dpm order. The codec is
  idle (no stream, `idle_bias_off`), registers and the HPOUT2 cap stay verified, jack detection
  works as at run time. (R11)
- **Failure policy**: a failed resume boot = the A5 service failure, plus star-a5's fail-closed
  (codec power cut, audio blocked for the boot; ends the boot only if the LDO34 off is not
  confirmed). The A2 rule stays for the two hardware states where the domain or the DSP is not
  under control: a DSP stop that cannot be confirmed, and a pd-aud power-on that cannot be
  confirmed (`pd_lost`; at `resume_noirq` the pinctrl restore would touch the unpowered domain).

### 12.5 Counters and the trial

`/sys/devices/platform/17c50000.abox/audio_pm` (`:3352`): `suspends resumed refused_busy
refused_state stop_dirty pd_kept_on failed pd_cycles last trial`. `a5_service` shows
`suspended`/`pending` during a cycle. Logging: the routine lines of a cycle (stop, pd-aud steps,
GIC/PMU/clock state, boot, `system suspend:`/`running again` lines; the ABOX SysMMU A2c lines;
the abox-a5 start line) are at info for the bring-up and the first 8 cycles, then at debug with
the hourly loglimit summary (`a2_info()`, `:118`; `sysmmu_a2c_ll`, `exynos-iommu.c:924`;
`a5_start_ll`). Failures, refusals and dirty stops are never limited.

Trial: `samsung,abox-a2-pm-test-ms` (ABOX node, 60000..900000, needs `samsung,abox-a2-service`,
`:2845`): `a2_pm_test_fn()` (`:3279`) on the freezable workqueue (never overlaps a real system
suspend) waits for RUNNING (up to 120 s past the time), then calls the same `prepare`,
`suspend`, `suspend_noirq`, the A2c off time, `resume_noirq`, `resume`, flushes the resume boot
and reports `audio selftest PM: PASS|FAIL|SKIP ...`. Trial DTB: 130 s. Daily: absent. r2: PASS
also needs the client ready (section 12.10).

### 12.6 R1-S3 and R1-S4: bounds

- S3: the A2 worker's first reads inside pd-aud (ABOX SFR VERSION/SYSPOWER_CTRL/STATUS/CPU PC,
  SYSREG_AUD MISC_CON) have their own 1 s bound before the firmware load (`:2014`); the firmware
  load stays outside every bound; the bring-up bound (90 s) starts after it as before.
- S4: `exynos9810_abox_a2_bound_begin()` (`:455`) no longer takes the hotplug lock for anyone.
  The caller pins itself (or keeps its pin), then arms the timeout by
  `smp_call_function_single(cpu, a2_bound_arm, b, 1)` (`:447`, `:502`) on another online CPU:
  the handler queues the delayed work on its own CPU, which is online while the IPI runs (an
  offline flushes pending IPIs before the CPU leaves); a later offline migrates the timer to a
  live CPU and the work runs from the disassociated pool. `-ENXIO` (CPU went offline) tries
  the next one; only with one CPU online is it queued locally. The IPI waits for the handler,
  so the timeout is armed before the guarded section starts.

### 12.7 Host model

`tools/testing/crownlte/audio-pm-model.py` (`python3 -I`): threads OPEN (lockless pre-check,
`sub_mutex` re-check, the open IPC needs RUNNING), UAIF (re-check under `a->lock`), PM (two
cycles: prepare, client commit with the synchronous `start_work` cancel, svc_up cleared under
`a->lock`, the users counted under `a->lock` and `sub_mutex`, restore on busy, SUSPENDED under
`svc_mutex`, resume), RBOOT (success or failure), START (cache sync needs RUNNING, backoff
retry), FAULT (optional). Invariants: I1 no DSP stop with an open stream/UAIF, I2 `svc_up` only
while RUNNING (or dead), I3 no deadlock, I4 a service that came back RUNNING ends with the
client up, nothing left SUSPENDED/PENDING, and a failed resume does not veto later suspends.

### 12.8 R1-S2: A3 retry, the card waits

- `exynos9810-audio-a3.c`: `a3_fail_permanent()` (`:436`): permanent = the A2 guard refusal
  (not `-EPROBE_DEFER`), a resume refused by the policy (`-EPERM`, `-ESHUTDOWN`, `-EINVAL`),
  `id`, `rev-changed`, `enable-bits-set`, `rail-unconfirmed`. Everything else is retried with
  5 s doubling to 5 min, no give-up (`:426`, `:657`); the codec was let go first (put, suspend
  wait, LDO34 read back), and the next attempt itself refuses at `codec-not-off-before` unless
  the codec is confirmed off. The attempt number is in the result; the per-register lines of
  attempts after the third are at debug, the result line never. The work is on the freezable
  workqueue (no codec access while devices are suspended).
- `exynos9810_audio_a3_status()` (`:391`): 1 passed, 0 pending/retrying, <0 permanent.
- `star-a5.c` `a5_register()` (`:1771`): gives up only on a permanent A3 failure (or a FAILED
  service as before); otherwise it waits for A3 and for deferred components, every 500 ms and
  after 600 s every 10 s, announced once (`a5_register_wait()`, `:1734`). Registration and the
  A5 self-test run on the freezable workqueue.

### 12.9 Also fixed (found while adding the card's PM)

`snd_soc_register_card()` sets the platform device's drvdata to the card (`soc-core.c:2531`).
star-a5 had set it to its own state and read it back as `struct star_a5` in `.shutdown`,
`a5_result` and `audio_blocked`, so after the card registered those read the card as the state
(the shutdown would cancel works at the wrong offsets), and `snd_soc_suspend()` read the state as
a card before registration. Latent since A5 (never run). Now drvdata is the card from probe on and
`a5_of_dev()` (`:1591`) finds the state around it.

### 12.10 int10 r2 (Sol R2): opens wait for the ABOX; the trial waits for the client

Line numbers at fd866d049.

**R2-S1 [should]: resume exposed PCM before the ABOX was usable.** `snd_soc_resume()` brings the
card back to D0 from its own work, independent of the freezable resume boot and of
`start_work`; an open in between reached `a5_pcm_open()` with `svc_up` false and got `-ENODEV`,
which ALSA's open loop does not retry. Now (`abox-a5.c`):

- One readiness waitqueue `ready_wq` (`:381`). Ready = `svc_up` with the service RUNNING (the
  DSP booted **and** the cache synced, config and firmware values replayed: `svc_up` is set
  only at the end of a successful `start_work`). Woken by `start_work` on success (`:2265`), by
  the service failure (`a5_svc_failed()`, `:2065`), by the card quarantine
  (`crownlte_abox_a5_quarantine()`, `:2395`, called first thing in star-a5's
  `a5_fail_closed()`, `star-a5.c:818`), and when a refused suspend puts `svc_up` back.
- `a5_wait_ready()` (`:2345`): usable -> go on; the service OFF/FAILED, dead or quarantined ->
  `-ENODEV` at once (also when woken); otherwise `wait_event_interruptible_timeout()` up to
  `A5_READY_WAIT_MS` = 40 s (`:2330`: the 30 s bound of the resume boot plus the sync and
  replay, which are 1 s-bounded IPCs/SFR writes); a signal or the freezer -> `-ERESTARTSYS`
  (the open restarts after the thaw); the bound -> `-ETIMEDOUT` and an error line (never
  limited). Never `-EAGAIN` for a blocking open: ALSA's open loop would then sleep on the PCM's
  `open_wait` with no bound.
- `O_NONBLOCK`: no wait, `-EAGAIN`; ALSA's open loop reports it as `-EBUSY` for a
  non-blocking open (its "would block"). The flag is the FE substream's `f_flags`
  (`snd_pcm_attach_substream()` sets it before the open ops); a BE (UAIF) startup, which DPCM
  runs before the FE's own open, looks at its FE clients (`a5_nonblock()`, `:2378`).
- `a5_pcm_open()` (`:2513`) and `a5_uaif_startup()` (`:2907`) wait there (`:2536`, `:2921`)
  instead of the old `-ENODEV`; the r1 re-checks under `sub_mutex` / `a->lock` stay, and a
  failed re-check (a suspend got in between, only possible with the trial) waits again with the
  same deadline (`:2551`, `:2928`).
- The waiter holds the card's PCM open/DPCM locks while it sleeps (as any blocking open op);
  nothing the readiness depends on takes them: the A2 resume boot, `start_work` (a5 locks, the
  svc API), the service failure and `a5_fail_closed()`. Other opens/route updates of the card
  wait at most the same bound.
- **Before the first service start** the same rule: the card registers at ~21 s, the service
  runs at ~40 s, and audioserver opens the primary output in between. Waiting turns that into a
  delay instead of a failed first open (a dropped boot or notification sound, an output marked
  broken until the next use); the 40 s bound keeps audioserver's start from hanging when the A2
  bring-up is slow (firmware load up to 60 s) or fails (then `-ENODEV` at once).

**R2-S2 [nit]: the trial could pass with PCM unusable.** The client reports readiness through a
new optional callback `abox_svc_client.ready()` (`exynos9810-abox-a2.h:133`; abox-a5
`a5_svc_ready()`, `:2407`: 1 usable, 0 pending, `-ESHUTDOWN` never in this boot, other
`-errno` = the last start attempt failed and is retried). After the resume boot, the trial
(`exynos9810-abox-a2.c:3359`) polls it every 100 ms up to `A2_PM_TEST_READY_MS` = 40 s
(`:402`): PASS only with 1; `-ESHUTDOWN` -> FAIL "client failed or audio quarantined after the
resume"; the bound -> FAIL "client not usable: register sync / replay failing|still pending";
no client -> FAIL. The result line has `client_ready_ms` and `client` (`:3389`).

**Model** (`audio-pm-model.py`, extended): OPEN and UAIF now wait like the code (woken when
ready or dead, the bound may expire at any step, a failed re-check waits again) and may start at
any point, so opens during the resume boot and during the replay are explored; one `start_work`
attempt may fail while RUNNING ("replay failing") and is retried; after each resume the trial
waits for the client (or its bound). New invariants: I6 an open/startup is never refused while
the ABOX is coming back (only dead or its bound), and an open past the wait never fails its open
IPC unless dead; I7 the trial passes only with the client ready. Result: PASS, 23178 states,
222 final states; mutations `no-wait` (I6) and `trial-no-ready` (I7) are caught, as are the
four r1 mutations.

### 12.11 int10 r3 (Sol R3): the PM trial never holds the freezer

Line numbers at d13f28959. **R3-S1 [nit]:** the r2 trial polled the client with `msleep()`
inside one item of `system_freezable_wq` for up to 40 s. The freezer waits for in-flight items
of freezable workqueues and gives up after 20 s, so a system suspend starting while the replay
retried could be aborted.

Now `a2_pm_test_fn()` (`exynos9810-abox-a2.c:3403`) is a state machine (`A2_PMT_*`, `:406`;
state in `struct abox_a2`, `:860`) whose invocations are all short and re-armed
(`a2_pm_test_rearm()`, `:3356`) with persistent deadlines:

| Phase | One invocation | Re-armed | Deadline |
|---|---|---|---|
| WAIT_RUNNING | service state read | 1 s | 120 s past the trial time (as before) |
| the cycle (`a2_pm_test_cycle()`, `:3362`) | prepare check, suspend, suspend_noirq, the 10 ms A2c off time (the only sleep), resume_noirq, resume (queues the resume boot) | - | the steps' own bounds (5 s each); normally well under 1 s |
| WAIT_BOOT (`:3432`) | resume boot pending/busy? then the service checks | 100 ms | `A2_PM_TEST_BOOT_MS` 35 s (`:405`; the boot's own bound is 30 s) |
| WAIT_READY (`:3465`) | `ready()` of the client | 100 ms | 40 s |

Between invocations the item is a timer only; a timer that expires while the workqueue is frozen
queues the item as inactive, which the freezer does not wait for. A real system suspend in
between is seen by a counter that only the PM core's `.suspend` entry bumps
(`a2_pm_sys_suspend()`, `:3589`; the trial calls the inner functions; r4, Sol R4-S1: bumped at
the commit point of `a2_pm_suspend()`, after every refusal check, so a suspend refused at
`.suspend` (e.g. a SysMMU fault after `.prepare`) does not invalidate the trial, and one that
commits and fails later still does): the next invocation ends
the trial with `INVALID trial invalidated: real suspend intervened (...)` and no verdict
(`a2_pm_test_invalidated()`, `:3343`). A suspend that the ABOX refused at `.prepare` (e.g. the
resume boot still busy) or never reached changes nothing and does not invalidate it. Reports:
`a2_pm_test_report()` (`:3324`), unchanged PASS/FAIL line.

**Audit of the other freezable items of the audio stack** (no change needed; none sleeps long
in one item):

| Item | Longest time in one invocation |
|---|---|
| A2 resume boot (`resume_work`) | the sum of its bounded waits, ~5.5 s: CPU on poll 0.1 s, "ready to sing" 5 s, ABOX_RESUME IPC 10 ms, the A2c cycle's CAL waits and 10 ms off time, firmware copy (memory); on a failure path the stop adds 0.2 s. A stall beyond that is what its 30 s bound turns into the A2 final stop; if a suspend's freezer gave up first, that suspend is only retried later |
| A3 check (`a3_work_fn`, retries re-armed) | codec runtime resume + SPI reads + the 2 s suspend wait |
| star-a5 registration (`reg_work`, waits re-armed) | one card registration (codec resume, cap check, extcon attach) |
| star-a5 self-test (`test_work`) | no sleep (reads) |
| star-a5 resume check (`pm_work`) | one state read, re-armed every 500 ms; on FAILED `a5_fail_closed()` (bounded ACPM off) |
| abox-a5 `start_work`, `comp_work`, `dead_work` | `system_wq`, not freezable; the start backoff is a re-armed delayed work, no sleep |

**r3 build and tests** (tree d13f28959): incremental Image 0 warnings, a further `make Image`
compiles nothing; W=1 (forced) 0 warnings / 0 errors on `exynos-iommu.c`,
`exynos9810-abox-a2.c`, `exynos9810-audio-a3.c`, `exynos9810-audio-a4a.c`, `abox-a5.c`,
`star-a5.c`; guard rc 0; shub-tlf 84 PASS, e9810-eint 102/0, shub-s3-model PASS, loglimit PASS,
rail-outcome 864/0; `audio-pm-model.py` PASS (23178 states, 222 final states) with its six
mutations caught; A5b r2 15497/0, r3 34267/0.

**r3 artifacts** (`/mnt/ssd/int10/ko-r3`): Image
a48c5000ba27f2b74781f58bd7b0356e987b3532f84afb657e69512fce2432fe; trial DTB 89981283, daily DTB
134f46d4, config c81676b4 unchanged. `rom-ram/pack-romram-int10-r3/recovery.img` (68149248
bytes, 0600; loader 42369cfe) 509bb82934ef5db79bb8756210586ae2aadb035efa2eefbd853854638342bec0,
`manifest.json` (0600) 56872839f5009f336d97aa1cbdc5f2a3e7c3a6dacea71fdb99bbdf9ef811ca1f;
`/mnt/ssd/int10/pack-int10-r3.sh`. Copied to
`C:\Users\Patrick\tools\trial-romram-20261104\int10-r3\` with PROVENANCE.txt (sha256
verified); `...\int10-r2\recovery.img` deleted after that.
