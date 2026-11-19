# crownlte MM0a: read-only PMU power-domain survey

Branch `crownlte-mm0a-survey` from int16 `e98ad47f0`, worktree `/mnt/ssd/mm0a` on gekko, build
directory `/mnt/ssd/mm0a-out`. Build only; nothing here has run on the phone.

Spec: the MM0a implementation brief (`mm0a-brief.md` revision 2, sha256 `de60fdf8...`, after Sol R4
S30-S33), from `multimedia-research-2026-11-19.md` section 5.4 and PARITY-GAPS P6. The brief is followed
exactly except where section 9 of this file says otherwise.

**Purpose.** The 4.9 phone shows every local power domain off at idle. 6.12 has no driver for MFC, G2D,
IVA, SCORE, VTS or ISP, so a domain that sboot leaves on would stay on for the whole boot. MM0a records,
with no side effects, the PMU state of the 16 CAL power domains from early boot through a UFS-held,
serial-only trial. The main outputs are the verdicts, stability and CONFIG consistency of **G2D** and
**MFC**; changes in other domains are observations.

**Status.** Code, DT, host tests and the build are done. Not done yet: the merge onto the UFS
query-guard branch, the pack, the section 6 item 2 check on the packed DTB, the Sol review (brief
section 9) and the run.

## 1. Commits

| Commit | Area | Subject |
|---|---|---|
| `fb97d5df9` | driver | soc: samsung: exynos9810-pd-survey: MM0a read-only PMU power-domain survey |
| `469909120` | DT | arm64: dts: exynos: crownlte: MM0a survey dtsi, trial and reference DTS |
| `5772be828` | tests/tools | tools/testing/crownlte: MM0a host tests, serial evaluator and DT check |
| (this file) | docs | Documentation: crownlte: mm0a-survey.md |

Base: `e98ad47f0` (crownlte-integration-16). The brief asks for a branch off the UFS query-guard base;
for this delivery the owner chose int16 HEAD, and the commits are merged onto `crownlte-ufs-query-guard`
before packing (section 8). Record that base too when packing.

## 2. What it reads

Only `regmap_read()` on the PMU syscon map (base 0x14060000), at these 32 byte offsets, in this order,
once each per sample:

| # | Domain | CONFIGURATION | STATUS |
|---|---|---|---|
| 0 | AUD | 0x4000 | 0x4004 |
| 1 | DCF | 0x4008 | 0x400c |
| 2 | DCPOST | 0x4010 | 0x4014 |
| 3 | DCRD | 0x4018 | 0x401c |
| 4 | DPU | 0x4020 | 0x4024 |
| 5 | DSPM | 0x4028 | 0x402c |
| 6 | DSPS | 0x4030 | 0x4034 |
| 7 | G2D | 0x4038 | 0x403c |
| 8 | G3D | 0x4040 | 0x4044 |
| 9 | ISPPRE | 0x4048 | 0x404c |
| 10 | ISPHQ | 0x4050 | 0x4054 |
| 11 | ISPLP | 0x4058 | 0x405c |
| 12 | IVA | 0x4060 | 0x4064 |
| 13 | MFC | 0x4068 | 0x406c |
| 14 | VTS | 0x4078 | 0x407c |
| 15 | CHUB | 0x4080 | 0x4084 |

**Verdict** from STATUS & 0xf: `on` = 0xf, `off` = 0, `ind` otherwise. A failed read of either register
of a domain gives `ind` for that domain. **cfgmismatch** (`!`): CONFIGURATION & 0xf is not 0xf for an
`on` domain, or not 0 for an `off` domain. It is recorded even when STATUS stays `on`.

Besides the PMU, each sample takes one informational snapshot: whether the platform device
`16030000.decon_f` exists and has a driver (`bus_find_device_by_name()`, read `dev->driver`,
`put_device()`; no device lock). It is not used for the verdicts or for PASS.

### 2.1 How the map is obtained (brief 3.1, Sol R4 S30)

In `subsys_initcall`:

1. `of_find_compatible_node(NULL, NULL, "crownlte,exynos9810-pd-survey")`; absent or not available:
   stop silently.
2. Read `crownlte,survey-first-ms`, `-period-ms`, `-count` (section 9 item 3 for bounds).
3. `of_parse_phandle(np, "samsung,pmu-syscon", 0)`.
4. Validate: compatible `samsung,exynos9810-pmu`; `of_address_to_resource()` gives exactly
   0x14060000 + 0x10000; no `clocks`, `resets` or `hwlocks` property. Otherwise
   `pmu-target rejected reason=...` and stop for good.
5. `device_node_to_regmap(pmu)`. This creates the syscon entry with `check_res = false`: no clock is
   attached and no reset is taken or deasserted. An existing entry (exynos-pmu or CAL `ra.c` may create
   it first; with this node neither attaches a clock or reset either) is returned as is.
6. `of_node_put()` of both nodes on every path. The syscon entry is never freed.

An error in step 5 at subsys logs `pmu-regmap error=<e> phase=subsys retry=late_init`; at
`late_initcall_sync` the procedure runs again from step 1, and a second error is final.

**Transitive path** (from the brief, checked again here on the 6.12 source): `exynos-pmu` matches the
node as `samsung,exynos7-pmu`, which has no match data, so no `pmu_secure` SMC regmap is registered
(`exynos-pmu.c` table; the only `of_syscon_register_regmap()` caller is that `pmu_secure` path, gs101
only). The syscon map is plain MMIO with no cache, no clock (`regmap_mmio_read()` then is one 32-bit
read) and no hardware spinlock. The `android_vh_regmap_update` vendor hook in `of_syscon_register()` has
no registered handler in this tree.

### 2.2 When

| Sample | When | phase | pidx |
|---|---|---|---|
| s=0 | right after the map, in the same initcall | `subsys` (or `late_init` after a retry) | `-` |
| s=1 | `late_initcall_sync` (only if the map came at subsys) | `late_init` | `-` |
| then 8 | `delayed_work` on `system_unbound_wq`, due at boottime 15000 + i x 15000 ms, i = 0..7 | `periodic` | `0`..`7` |

10 samples (s=0..9) when the map came at subsys, 9 (s=0..8) after a late retry. The due time is
recomputed from boottime for each sample, so a late timer does not shift the later ones. After the
last periodic sample come the summary records and `done`. A reboot notifier sets a stop flag and cancels
the pending work; it logs nothing.

## 3. Record formats (brief section 5)

Every line starts with `mmpd-survey: ` and is at most 900 bytes: the message is built in a buffer of
900 - 13 bytes, so a longer one would be truncated and then fail to parse on the host. The longest line
in the host harness is 455 bytes (part=1/2). Any other `mmpd-survey:` text is a FAIL.

**Target** (exactly one outcome):

```
mmpd-survey: pmu-target ok node=/soc@0/system-controller@14060000 res=0x14060000+0x10000 compat=exynos9810-pmu clocks=no resets=no hwlocks=no via=device_node_to_regmap phase=<subsys|late_init>
mmpd-survey: pmu-target rejected reason=<compat|res|clocks|resets|hwlocks|phandle> phase=<subsys|late_init>
mmpd-survey: pmu-regmap error=<e> phase=subsys retry=late_init
mmpd-survey: pmu-regmap error=<e> phase=late_init final
```

`<e>` is the negative errno, e.g. `-517`.

**Per sample** (two lines):

```
mmpd-survey: s=<n> part=1/2 t_ms=<boottime ms> phase=<subsys|late_init|periodic> pidx=<0..7|-> dpu=<on|off|ind> decon_drv=<present|absent|nodev> raw=AUD:<cfg>/<sta> DCF:... CHUB:<cfg>/<sta>
mmpd-survey: s=<n> part=2/2 verdict AUD=<on|off|ind>[!] DCF=... CHUB=...
```

`<cfg>`/`<sta>` are `%08x`, or `ERR<errno>` (positive errno, e.g. `ERR22`) for a failed read.
`dpu=` is the same sample's DPU verdict.

**Summary** (after the last periodic sample):

```
mmpd-survey: summary samples_logged=<k> first_phase=<subsys|late_init> periodic=<8>
mmpd-survey: candidate G2D verdicts=on:<a>,off:<b>,ind:<c> stable=<yes|no> cfgmismatch_samples=<m>
mmpd-survey: candidate MFC verdicts=... stable=... cfgmismatch_samples=...
mmpd-survey: changes part=<i>/<p> total=<T> <NAME>:s<i>=<v>->s<j>=<v>@<t_ms> ...
mmpd-survey: done reads=<count> errors=<count>
```

Changes are between consecutive samples, in sample then table order, `@<t_ms>` is the later sample's
time; at most 8 per line, `p = max(1, ceil(T/8))`; `T = 0` gives `changes part=1/1 total=0 none`. The
worst case, every domain changing at every step, is 144 changes in 18 lines (harness scenario `toggle`).
The kernel's `stable=` and counts are over all samples it took; the host recomputes them (section 4).

Example (host harness, G2D STATUS on with CONFIG 0):

```
mmpd-survey: s=0 part=1/2 t_ms=900 phase=subsys pidx=- dpu=on decon_drv=present raw=AUD:00000000/00000000 DCF:0000000f/0000000f ... G2D:00000000/0000000f ... CHUB:00000000/00000000
mmpd-survey: s=0 part=2/2 verdict AUD=off DCF=on DCPOST=off DCRD=off DPU=on DSPM=off DSPS=off G2D=on! G3D=off ISPPRE=off ISPHQ=off ISPLP=off IVA=off MFC=off VTS=off CHUB=off
mmpd-survey: candidate G2D verdicts=on:10,off:0,ind:0 stable=yes cfgmismatch_samples=10
```

## 4. How to judge a run (brief section 8)

```
tools/testing/crownlte/mm0a-eval.py <pack-dir>/serial-ready.bin --runner success|fail \
    --runner-version <v> --static pass|fail [--json out.json]
```

The last line is `mm0a-eval: RESULT=<PASS|INCONCLUSIVE|FAIL>` (exit 0 / 2 / 1). `--runner` is the trial
runner's status (its confirmed new 4.9 boot and verified RECOVERY restore); `--static` is the outcome of
the forbidden-call grep and the section 6 DT checks. Either missing means not established, so at best
INCONCLUSIVE.

**Parsing.** Only sequenced kmsg frames (`^<prio>,<seq>,<us>,[^;]*;message`), deduplicated by seq.
Console copies, `L;` logcat copies and kmsg dictionary lines are ignored. A seq seen with two
different texts is capture corruption (INCONCLUSIVE). kmsg seq gaps are listed. A sample is
**observed** only if both its parts are present; samples with one part missing are listed.

Every survey frame is checked against section 3: format, the expected phase/pidx for its `s=`, the 16
domains in table order, `dpu=` and every part=2/2 verdict and `!` recomputed from part=1/2's raw values,
increasing time and seq, one record per `s=`/part, the change parts consistent and complete, nothing
after `done`.

**PASS** needs all of:

1. exactly one `pmu-target ok` (res 0x14060000+0x10000, clocks/resets/hwlocks no, phase subsys, or
   late_init after a retry record); no `rejected` or `final`;
2. s=0 and the late_init sample observed, at least 6 of the 8 periodic samples observed, no `ERR`,
   `done ... errors=0`;
3. at least one observed periodic sample with both parts' seq after the PID1 frame
   `crownlte-diag: UFS readiness snapshot complete; probe remains held` (the last one if repeated);
4. the held-UFS frames: `exynos9810-ufs 11120000.ufs: diagnostic first probe held for USB host`,
   `crownlte-diag: ROMRAM PID1 running; UFS first probe held for host handshake`, and item 3's frame;
5. no `UFS probe frame accepted` or `ROMRAM start frame accepted` frame; every `crownlte-diag: alive`
   heartbeat with `probe_req=0 probe_ok=0 start_req=0 container=0`, `ready` never back to 0 after 1, at
   least one heartbeat with `ready=1` and one before the deadline records; no `scsi host`, `ufshcd`,
   `UFS probe bind` or other `11120000.ufs` frame after the held record;
6. `crownlte-diag: independent timer event=2 reason=1 ... elapsed_ms=` within 5 s of 420000, and the
   `diagnostic deadline reached; independent child requesting default restart` frame;
7. runner success;
8. no `Unhandled fault`, `SError`, `Internal error`, `WARNING:` or `BUG:` frame (word-bounded, so
   `DEBUG:` does not count), and no survey frame outside section 3;
9. static checks passed.

**FAIL:** a `rejected` or `final` record; any `ERR` read; any probe/start frame, nonzero heartbeat
counter or UFS probe progress; any fault frame; any malformed, duplicate or inconsistent survey record
(including a kernel verdict that disagrees with its own raw values, or a line over 900 bytes); static
checks failed.

**INCONCLUSIVE** (not PASS, not FAIL): target, summary, candidate, change part or `done` record missing;
s=0 or the late_init sample missing; fewer than 6 periodic samples; no sample in the held window; a
held-UFS or deadline record missing; heartbeat fields missing or `ready` anomalies; runner no success or
not given (vehicle check); static checks not given.

**Host-computed results** (they feed G-MMPD / G-MMPD-FIRST): for G2D and MFC the verdict counts over
the observed samples, `stable = yes` iff all observed samples agree, and the number of observed samples
with `!` (reported even when every STATUS reads `on`); the per-domain verdict table; every change
between consecutive observed samples with its time. The kernel's candidate lines and change records are
cross-checked against these; a mismatch is printed as `CROSS-CHECK MISMATCH` and does not change the
result. With unobserved samples only `stable=` is compared, and a note says so.

## 5. Read-only evidence

### 5.1 Forbidden-call grep (brief section 2)

```
$ grep -nE 'regmap_(write|update|set|clear|raw|bulk_write|multi_reg)|regmap_init|devm_regmap|syscon_regmap_lookup|syscon_node_to_regmap|of_syscon_register|of_clk_get|\bclk_|\bdevm_clk|reset_control|hwspin|writel|iowrite|ioremap|of_iomap|\bcal_|exynos_smc|arm_smccc|pm_runtime|genpd|dev_pm_domain|iommu|device_lock' drivers/soc/samsung/exynos9810-pd-survey.c
$ echo $?
1
```

No output. `mm0a-survey-test.sh` runs the same grep and also requires the driver's only
regmap/syscon calls to be exactly `device_node_to_regmap(` and `regmap_read(`.

### 5.2 Undefined symbols of the built object

`llvm-nm-18 -u /mnt/ssd/mm0a-out/drivers/soc/samsung/exynos9810-pd-survey.o`:

```
__msecs_to_jiffies  __of_parse_phandle_with_args  __stack_chk_fail  _printk  bus_find_device
cancel_delayed_work_sync  delayed_work_timer_fn  device_match_name  device_node_to_regmap
ktime_get_with_offset  memset  of_address_to_resource  of_device_is_available
of_device_is_compatible  of_find_compatible_node  of_find_property
of_property_read_variable_u32_array  platform_bus_type  put_device  queue_delayed_work_on
register_reboot_notifier  regmap_read  snprintf  system_unbound_wq  vscnprintf
```

### 5.3 Why no path can write a register, enable a clock, deassert a reset, power a domain or issue an SMC

- **Hardware access.** The object's only hardware-reaching import is `regmap_read`. Everything else is
  DT lookups, printk, time, workqueue, the reboot notifier chain and the platform-bus lookup, none of
  which touches a device register. The driver has no `__iomem` pointer, no MMIO accessor and no inline
  assembly. Every `regmap_read()` call site is in `mmpd_read_one()`, called only from
  `mmpd_take_sample()` with `mmpd_domains[i].cfg` / `.sta`, a `static const` table of the 32 offsets.
- **The map.** It is set only from `device_node_to_regmap()`, and only after the node checks, so it is
  the syscon of `/soc@0/system-controller@14060000`. That function's `check_res = false` path does not
  get a clock or a reset. If another driver created the entry first, both possible creators
  (`exynos-pmu`'s `syscon_node_to_regmap()` and CAL `ra.c`'s compatible lookup) use the same node,
  which has no clocks/resets/hwlocks, so no clock is attached and no reset deasserted there either. No
  SMC-backed regmap can be registered for this node (section 2.1). So `regmap_read()` is a plain MMIO
  read of a PMU status/configuration register, which has no side effect.
- **Clocks, resets, power domains, SMC.** No clock, reset, genpd, runtime-PM, power-domain, IOMMU or
  SMC symbol is imported (5.2). The DT node has no `power-domains`, `clocks`, `resets`, `interrupts` or
  wakeup property (section 6). The driver is not a platform driver: no device is bound, so the driver
  core attaches no PM domain, and nothing runs at suspend.
- **The decon snapshot** takes and drops a device reference and reads one pointer; it calls no driver
  code and takes no device lock.
- **Host harness proof.** `mm0a-survey-test.c` compiles the unchanged driver against empty
  `<linux/*.h>` shims and declares only the read-side API, with
  `-Werror=implicit-function-declaration`: a call to any write, clock, reset, power or SMC function
  would not compile. In all 19 scenarios it checks that only the 32 allowlisted offsets are read, each
  exactly once per sample.

## 6. DT check (brief section 6)

`tools/testing/crownlte/mm0a-dt-check.py` (phandle-aware `tree()` from
`/mnt/ssd/int14-tools/i14check.py`, as `r4check.py` uses it, plus a raw FDT parse for `/model` and the
resolved target). Both DTBs were built with `/mnt/ssd/int14-tools/romram-src/build-dtb.sh`
(`KSRC=/mnt/ssd/mm0a`, `KO=/mnt/ssd/mm0a-out`) at `469909120`. Each has the same 33 pre-existing dtc
warnings as the int16 trial DTBs.

| DTB | sha256 |
|---|---|
| trial `exynos9810-crownlte-romram-v23a-int16-mm0a.dtb` | `3aeba28fa6e2299dd018d5da1504c4490723ac9564c6ea8d24a3e70c85780491` |
| reference `exynos9810-crownlte-romram-v23a-int16-mm0a-ref.dtb` (int14 trial + fw-path, never packed) | `227286c65305eb3864ecc4c1f55a3dc4e2428da614b1023fadb94bec29ac3e27` |

Result (`/mnt/ssd/mm0a-tools/dt-check.log`):

```
tree diff (ref -> trial), 6 properties:
   /pd-survey/compatible: None -> "crownlte,exynos9810-pd-survey"
   /pd-survey/crownlte,survey-count: None -> <0x08>
   /pd-survey/crownlte,survey-first-ms: None -> <0x3a98>
   /pd-survey/crownlte,survey-period-ms: None -> <0x3a98>
   /pd-survey/samsung,pmu-syscon: None -> </soc@0/system-controller@14060000>
   /pd-survey/status: None -> "okay"
PASS  item 3: only difference is /pd-survey with exactly its six properties
PASS  item 4: trial /model is the brief's string
PASS  item 5: phandle resolves to /soc@0/system-controller@14060000
PASS  item 5: target compatible = ['samsung,exynos9810-pmu', 'samsung,exynos7-pmu', 'syscon']
PASS  item 5: target reg = ['0x14060000', '0x10000'] (address-cells 1, size-cells 1) -> 0x14060000+0x10000
PASS  item 5: target has no clocks / resets / hwlocks / power-domains; status absent
PASS  survey node has no power-domains / wakeup-source / interrupts / clocks / resets
PASS  item 6: UFS node /soc@0/ufs@11120000 has crownlte,read-only-diagnostic
PASS  item 6: no 'ref_clk' / 'ref-clk-freq' string in the trial DTB
PASS  item 6 config: SCSI_UFS_CROWNLTE_DIAGNOSTIC_RO=y, SCSI_UFS_BSG and CHR_DEV_SG not set, EXYNOS9810_PD_SURVEY=y
PASS  only the mm0a trial DTS includes the survey dtsi
mm0a-dt-check: PASS
```

The trial `/model` is exactly the brief's string; the reference keeps int14's. A swapped run (reference
as trial) FAILs 6 checks. Still open: item 2 (the DTB extracted from the packed recovery.img equals the
built one; `--extracted`), the query-guard config option, and the capture-script check. All three
belong to the pack.

## 7. Build

- `make O=/mnt/ssd/mm0a-out ARCH=arm64 LLVM=-18`.
- Config: int16's `31502178...` (`/mnt/ssd/int16-out/.config` = `crownlte-int14.config`) plus
  `CONFIG_EXYNOS9810_PD_SURVEY=y`, through olddefconfig. Result `86caa9c2b9bb2eb1198f6507b5da1860883df06b122f6dcaf49374e55d866471`.
  The whole delta is that one line (the dependencies SOC_EXYNOS9810, MFD_SYSCON and OF were already
  `=y`).
- rc 0. 73 warnings, all the pre-existing vendor bcmdhd ones. W=1 on `exynos9810-pd-survey.c`:
  0 warnings. A re-make compiles nothing.
- Image `63e6c6371d7c1e4d0746208a3cecec035b99ff9647a12a02a52c42ffc7b5751f` (source = `fb97d5df9`;
  later commits change no kernel source). Image.gz `e1b5132e...`, vmlinux `56e927a4...`.
- System.map has `mmpd_subsys_init` (initcall level 4) and `mmpd_late_init` (7s).

This Image is not the pack Image: the pack needs the query-guard branch plus these commits (brief
section 7).

## 8. Host tests

`tools/testing/crownlte/mm0a-survey-test.sh` (from the tree; log `/mnt/ssd/mm0a-tools/tests.log`),
**PASS**:

- the forbidden-call grep (empty) and the regmap/syscon call set;
- the real driver in the host harness, 19 scenarios, 0 failed harness checks. The scenarios: normal,
  early lookup error with late retry, final, the six rejections, out-of-range DT config, a failed read,
  every domain toggling (144 changes, 18 lines), partial STATUS, CONFIG/STATUS mismatch, decon
  absent/unbound, reboot during the periodic phase, no node, disabled node. Each scenario's output,
  wrapped in a synthetic READY-only capture, gets the expected result from `mm0a-eval.py`;
- `mm0a-eval-test.py`: 34 synthetic cases, 0 bad. They cover console/logcat copies and replayed frames,
  capture gaps (one part / whole samples / truncated capture / lost s=0), the early-lookup error with a
  late retry (success, final, late record lost), CONFIG/STATUS mismatches (reported; kernel verdict or
  `!` disagreeing with raw = FAIL), the 144-change set split into 18 lines, a lost change part, an
  unsplit line over 900 bytes, 9 entries on a line, kernel/host `stable=` disagreement, unknown and
  duplicate records, a wrong pidx, no held-window sample, probe/start frames, nonzero heartbeat
  counters, UFS progress, fault frames (and `DEBUG:` not counted), missing vehicle records,
  runner/static outcomes, and a seq with two texts.

`mm0a-eval.py` on the real int16-sleepu-r7 capture (a probe+start run, no survey) gives FAIL for the
probe/start frames and nonzero heartbeat counters, as it should. Its held, snapshot, heartbeat and
deadline frames parse.

## 9. Brief ambiguities and how they were resolved (the more conservative reading)

1. **`<&pmu_system_controller>`.** The romram DTS chain is a flattened DTS with no such label, so dtc
   rejects it. The dtsi uses `<&{/soc@0/system-controller@14060000}>`, the form the other crownlte
   dtsi files use. It is the node the brief names, and section 6 item 5 checks the resolution.
2. **Base commit.** The brief says to branch off the query-guard base. The owner's task fixed int16
   `e98ad47f0` and a later merge onto `crownlte-ufs-query-guard`; the pack PROVENANCE records both.
3. **Survey properties missing or out of range** (first-ms > 600000, period outside 1000..600000,
   count outside 1..8): the brief defines no record. The driver logs
   `mmpd-survey: survey-config rejected phase=<p>` and stops before touching the PMU. This record is
   deliberately outside section 5, so the host reports FAIL rather than a silent INCONCLUSIVE. It cannot
   happen with the trial DTB (section 6 asserts 15000/15000/8).
4. **A failed CONFIG read with a good STATUS:** the domain is `ind`, with no `!`. Any failed read of a
   domain makes it indeterminate.
5. **`ERR<errno>`:** the positive errno (`ERR22`). The host accepts either sign.
6. **Rejection at the late retry:** the brief shows `phase=subsys` for rejections. On the retry the
   driver prints the actual phase (`late_init`). The DT cannot change between the two, so this cannot
   happen. The host FAILs either way.
7. **Heartbeat scope (item 5):** every heartbeat in the capture is checked, not only those up to the
   deadline (a superset). Missing counter fields, or `ready` going from 1 back to 0, are INCONCLUSIVE.
   They are not FAIL because they show no probe.
8. **"≈420000":** within ±5000 ms; outside that range is INCONCLUSIVE.
9. **UFS probe progress:** any `scsi host`, `ufshcd`, `UFS probe bind` or `11120000.ufs` frame after
   the held record, other than a repeat of the held record itself.
10. **Internal inconsistencies** (a kernel verdict or `!` disagreeing with its own raw values, a wrong
    phase/pidx, time or seq going backwards, a duplicate record, a malformed change set) are treated
    as "an `mmpd-survey:` frame outside section 5", that is FAIL.
11. **The reboot notifier stays registered after the last sample.** Unregistering from the work could
    deadlock against a reboot chain that is waiting in `cancel_delayed_work_sync()` for that work.
    Cancelling idle work is harmless.
12. **Header comments** were added to the dtsi (SPDX and a short note); the DTB content is exactly the
    brief's (section 6).

## 10. Before the run

1. Merge these commits onto `crownlte-ufs-query-guard`, then rebuild with the same config delta plus the
   guard option.
2. Rebuild the two DTBs at the merged commit and rerun `mm0a-dt-check.py`. Pack, then pass the DTB
   unpacked from recovery.img with `--extracted`.
3. Rerun `mm0a-survey-test.sh` and the forbidden-call grep on the merged tree.
4. Sol review (brief section 9), then the pack, the capture-script check (READY-only: contains
   `CROWNLTE-UFS-READY-1`, not `CROWNLTE-UFS-PROBE-1` or `CROWNLTE-ROMRAM-START-1`), and
   `run-trial.sh <pack-dir> 470 <pack-dir>\ready-capture.ps1`.
5. Judge with `mm0a-eval.py` (section 4).
