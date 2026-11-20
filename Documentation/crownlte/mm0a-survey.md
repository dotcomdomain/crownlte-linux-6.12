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

**What s=0 shows.** The first sample is taken at `subsys_initcall` (or `late_initcall_sync` after a
retry), after earlier kernel init has run. It is the *state at subsys_initcall*. By itself it does not
attribute that state to the bootloader: a kernel component that ran earlier could have changed a
domain. The evaluator labels it that way.

**Status.** Code, DT, host tests and the build are done; Sol R1-R4 fix rounds applied (sections 11-14;
rounds 2-4 changed host tools only).
Not done yet: the merge onto the UFS query-guard branch (waits for that branch's approval), the pack,
the pack-stage DT/binding checks (section 6), the next Sol review and the run.

## 1. Commits

| Commit | Area | Subject |
|---|---|---|
| `fb97d5df9` | driver | soc: samsung: exynos9810-pd-survey: MM0a read-only PMU power-domain survey |
| `469909120` | DT | arm64: dts: exynos: crownlte: MM0a survey dtsi, trial and reference DTS |
| `5772be828` | tests/tools | tools/testing/crownlte: MM0a host tests, serial evaluator and DT check |
| `d31d9dc54` | docs | Documentation: crownlte: mm0a-survey.md |
| fix round 1 | driver, tests/tools, docs | section 11 |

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
last periodic sample come the summary records and `done`. A reboot notifier sets a stop flag and
disables the work with `disable_delayed_work_sync()` (cancel, wait for a running sample, and refuse
every later enqueue, so a reboot between the notifier's registration and the first enqueue cannot
leave a timer pending); it logs nothing.

An overdue sample is queued with no delay, so after a long stall (for example a timer delayed across a
suspend) several samples can come almost together. The evaluator catches this with per-sample time
windows (section 4).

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
    --runner-version <v> --static pass|fail --capture-log <pack-dir>/capture.log [--json out.json]
```

The last line is `mm0a-eval: RESULT=<PASS|INCONCLUSIVE|FAIL>` (exit 0 / 2 / 1). `--runner` is the trial
runner's status (its confirmed new 4.9 boot and verified RECOVERY restore) and `--runner-version` the
runner version used; `--static` is the outcome of the forbidden-call grep and the section 6 DT checks.
Any of them missing means not established, so at best INCONCLUSIVE. The rules below are the fix round 2
rules (sections 11 and 12).

**Parsing.** Only sequenced kmsg frames are evidence:
`^<prio 1-3 digits>,<seq 1-8 digits>,<usec 1-15 digits>,<flag - c or +>[,<fields>];<message>`, every
number ASCII-only and bounded (a line that starts like a frame but breaks this is a malformed header,
INCONCLUSIVE). Frames are deduplicated by seq, kmsg timestamps kept. `/dev/kmsg` escapes every byte
outside 0x20..0x7e, so a genuine frame body is printable ASCII. `L;` logcat copies, `P;` container lines,
kmsg dictionary lines and any other unsequenced text never count as presence. They and every copy of
every frame are still scanned for probe/start, fault and UFS-probe-progress text, which is a FAIL
wherever it appears (the brief's patterns; `DEBUG:` does not match `BUG:`).
- **Splices and corrupt copies (S9).** A frame copy is spliced or corrupt if its body holds an embedded
  frame header, a `L;`/`P;` line start, a kmsg dictionary key (`SUBSYSTEM=`, `DEVICE=`), or a byte outside
  printable ASCII. A seq is kept only if its content is settled: exactly one clean copy, and every other
  copy a splice with the same identity (prio, timestamp, flag) whose text before the splice point is a
  prefix of the clean one. Anything else (a spliced or corrupt single copy, two different clean copies,
  a different identity) makes the seq **lost**, whatever its text.
- **Capture loss (S1, S8).** kmsg seq starts at 0, so every seq from 0 to the last one seen without a
  settled frame is lost; gaps are kept as intervals. **Every gap is INCONCLUSIVE.** Owner and Sol
  ruling (R2): a gap could be cleared only with independent evidence that every missing seq was a survey
  record *and* that the transport deletes whole frames only. This capture path also splices frame
  contents, so nothing is cleared until a clean capture path proves that. Every absent mandatory survey
  record is INCONCLUSIVE too, including one absent from an interval with no missing seq at all. A
  diagnostic lists, per absent record, the gap slots its print order and its sample's time window would
  allow, or "no eligible slot" when capture loss cannot explain it.
- **Device-side loss.** A heartbeat with `kmsg_lost` or `cache_dropped` nonzero is INCONCLUSIVE, gaps
  or not.
- **Exact vehicle records.** The held, PID1, snapshot and deadline records must be the exact build-60
  texts. Every heartbeat must match the full build-60 field grammar (all 35 heartbeats of the real r7
  capture do). Its constant fields (`USB stage`, `errno`, `udc`, `kernel`, `ufs_stage`, `ufs_errno`,
  `sleep_ok`) must be identical in every heartbeat of the run. The timer record must full-match, with
  `errno=0` and `clock_sample_valid=1`. Anything else is malformed: INCONCLUSIVE.

**Fix round 4 rules** (section 14), all INCONCLUSIVE unless stated:
- **End of capture.** `--capture-log` (the READY-only script's `capture.log`) must show:
  - exactly one port open, from 0 bytes;
  - `READY sent`;
  - exactly one drop whose running total equals the file size;
  - the port gone after the drop;
  - `done bytes=` equal to the file size, as the last line.

  That is, the stream ended because the phone restarted, and the file holds every byte received.
  `PROBE`/`START` in the log is a FAIL. Without a log the end of the capture is not established.
- **Vehicle records.**
  - Heartbeat k must exist with `elapsed_ms` in [15000 k, 15000 k + 2000] for every k up to the
    deadline (build-60 writes 28). Heartbeat 0 must be `ready=0` and the frame right after the
    snapshot.
  - `crownlte-diag:`/`mmpd-survey:` text anywhere but the start of a record is malformed.
  - Every timer event record must be well formed with `reason=1 errno=0 clock_sample_valid=1`; only
    events 1 and 2, each at most once.
  - The deadline record at most once.
  - Any build-60 restart-path record (`independent restart syscall returned`, `... timer restart
    returned`, `early restart returned`, timer child reaped/creation failed/waitpid failed, `host DONE
    frame accepted`, stage disabled) makes the run INCONCLUSIVE, whatever the runner says.
- **Kernel summary.** Any CROSS-CHECK MISMATCH is INCONCLUSIVE.
- **Frame headers.** Canonical decimal only: a leading zero, or a line over 4096 bytes, is a malformed
  header. Copy identity keeps every header field as spelled.

Because every gap or absent record is INCONCLUSIVE, the brief's "at least 6 of 8 periodic samples" rule
is still checked but cannot by itself make a run with lost samples PASS.

A sample is **observed** only if both its parts are present. Every survey frame is checked against
section 3: format with bounded numbers (s=0..9, at most 8 changes per line, at most 144 changes in 18
parts on the subsys path and 128 in 16 after a late retry; anything larger is rejected before it is
used), `node=/soc@0/system-controller@14060000`, the expected phase/pidx for its `s=`, the 16 domains in
table order, `dpu=` and every part=2/2 verdict and `!` recomputed from part=1/2's raw values, one
record per key, all survey records in the kernel's print order.

**PASS** needs all of:

1. exactly one `pmu-target ok` (node, res 0x14060000+0x10000, clocks/resets/hwlocks no, phase subsys,
   or late_init after a retry record); no `rejected` or `final`;
2. s=0 and the late_init sample observed; **completion totals** of the path: subsys
   `summary samples_logged=10 periodic=8`, `done reads=320`; late retry 9 / 8 / 288; candidate counts
   adding up to the sample count; `done ... errors=0`; no `ERR`;
3. **cadence**: at least 6 of the 8 periodic samples observed *and timed*. pidx i is due at boottime
   15000 + 15000 i ms. More than 20 ms early is a FAIL (the driver cannot do it); more than 2000 ms late
   does not count as timed. s=0 and the late_init sample come before 15000 ms. Each sample's `t_ms`
   (boottime) is within 2000 ms of its frame's kmsg timestamp;
4. **held window**: at least one timed periodic sample with both parts after the (last)
   `crownlte-diag: UFS readiness snapshot complete; probe remains held` frame;
5. **ordered vehicle chain**: `exynos9810-ufs 11120000.ufs: diagnostic first probe held for USB host`,
   then `crownlte-diag: ROMRAM PID1 running; UFS first probe held for host handshake`, then the
   snapshot frame, in seq order;
6. **no probe or start**: no `UFS probe frame accepted` / `ROMRAM start frame accepted` text anywhere;
   no `scsi host`, `ufshcd`, `UFS probe bind` or other `11120000.ufs` frame after the held record;
   every `crownlte-diag: alive` heartbeat well formed (the full field grammar, each key once) with
   `probe_req=0 probe_ok=0 start_req=0 container=0` (a duplicated key with any nonzero value is a FAIL);
7. **held-state evidence through the deadline**: the heartbeats before the deadline records have
   increasing `elapsed_ms` with no hole over 20 s (start, between heartbeats, and to 420000); each
   heartbeat's `elapsed_ms` agrees within 5 s with its kmsg timestamp minus the PID1 frame's; the
   first `ready=1` heartbeat comes before the deadline records and `ready` never goes back to 0;
8. **deadline**: `crownlte-diag: independent timer event=2 reason=1 errno=0 elapsed_ms=<420000 +- 5000>
   clock_sample_valid=1` after the survey's `done`, its elapsed time consistent (5 s) with its kmsg
   timestamp minus the PID1 frame's; then the `diagnostic deadline reached; independent child requesting
   default restart` frame. kmsg timestamps may not step back more than 50 ms along seq;
9. no capture loss at all (no gap, no lost seq, no absent survey record); no device-side loss;
10. runner success with a recorded version; static checks passed;
11. no fault text and no survey frame outside section 3.

**FAIL:** a `rejected` or `final` record; a wrong target node/res; any `ERR` read; probe/start text
anywhere, a nonzero heartbeat counter or UFS probe progress (text anywhere, or a frame after the held
record); fault text anywhere; any malformed, out-of-range, duplicate (records or change entries),
out-of-order or self-inconsistent survey record, a periodic sample with `pidx=-` or before its due
time, or completion totals that do not match the path; static checks failed.

**INCONCLUSIVE** (not PASS, not FAIL): any missing record or sample; any capture gap, lost seq, absent
survey record or device-side loss; a malformed frame header, vehicle record, timer record or heartbeat;
heartbeat constant fields that change; fewer than 6 timed periodic samples; no timed sample in the held
window; an out-of-order vehicle chain, deadline or READY evidence; clock disagreements; heartbeat holes;
runner no success, no version, or not given; static checks not given.

**Host-computed results** (they feed G-MMPD / G-MMPD-FIRST): for G2D and MFC the verdict counts over
the observed samples, `stable = yes` iff all observed samples agree, and the number of observed samples
with `!` (reported even when every STATUS reads `on`); the per-domain verdict table; every change
between consecutive observed samples with its time; a change across a missing sample is shown with its
observation interval (`s4..s6`). The report labels s=0 as the state at subsys_initcall ("What s=0 shows", top).

**Kernel cross-check** (reported as `CROSS-CHECK MISMATCH`; since fix round 4 any mismatch makes the run
INCONCLUSIVE, section 14): for every pair
of consecutive observed samples, the kernel's change entries must equal the host's exactly (values and
`@t_ms`). Across a missing sample, the kernel's entries for that interval must chain from the first
observed value to the last. Every kernel entry must agree with each observed endpoint. The candidate
counts are compared when all samples were observed, and a kernel `stable=yes` contradicting the host
always.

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
delayed_work_timer_fn  device_match_name  device_node_to_regmap  disable_delayed_work_sync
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
  would not compile. In all 20 scenarios it checks that only the 32 allowlisted offsets are read, each
  exactly once per sample.

## 6. DT check (brief section 6)

`tools/testing/crownlte/mm0a-dt-check.py`: a bounded raw FDT parse plus the phandle-aware `tree()` from
`/mnt/ssd/int14-tools/i14check.py` as `r4check.py` uses it.
- The parse checks every header offset and size against the declared and the actual blob size, and
  bounds every scan; a malformed DTB is a FAIL, never a hang (S14).
- The node set must be the reference's plus exactly `/pd-survey`, every property of every common node
  must be byte-identical except the root `/model` (S11), and the memory reservation block identical.

Both DTBs were built with `/mnt/ssd/int14-tools/romram-src/build-dtb.sh` (`KSRC=/mnt/ssd/mm0a`,
`KO=/mnt/ssd/mm0a-out`) at `469909120`, and rebuilt byte-identical at fix rounds 1 and 2. Each has the
same 33 pre-existing dtc warnings as the int16 trial DTBs.

**Two stages.** Without the pack inputs the checker ends in `PARTIAL` (exit 3), never `PASS`. A final
`PASS` (exit 0) needs `--record <D>/record.json --recovery <pack>/recovery.img --shim-elf
<pack>/shim-out/uniLoader.o` (S10; the shim ELF since fix round 3, section 13).

1. **Build record**, made on the build host right after the build:

   ```
   tools/testing/crownlte/mm0a-build-record.py --tree <merged tree> --build-dir <O> --out-dir <D>
   ```

   It records the tree HEAD and any tracked changes; the approved guard commit that is an ancestor of
   HEAD, or null; the survey driver's git blob; the build dir's source; the Image sha256 and size; the
   config embedded in the Image (IKCONFIG, extracted in Python) and the build `.config`; and both DTBs,
   rebuilt there from the tree and written to `<D>`. It prints the record's sha256 for the pack
   PROVENANCE.
2. **Pinned identities.** `PINNED_GUARDS` (approved guard commit -> marker `ufs diag guard self-test:`)
   and `PINNED_SURVEY_BLOBS` live in `mm0a-build-record.py`. They change only by a reviewed commit and
   have no command-line override. `PINNED_GUARDS` is **empty** until `crownlte-ufs-query-guard` is
   approved, so no pack can pass the binding before then. The pinned survey blob is `45646d26ecbe`, the
   fix round 1 driver.
3. **`mm0a-dt-check.py --record ... --recovery ...`** requires:
   - the record made by this tree's `mm0a-build-record.py` (tool sha256);
   - its guard commit pinned and its survey blob pinned;
   - no tracked changes, the build dir's source equal to the tree, and the embedded config equal to the
     build `.config`;
   - `--trial`/`--ref` equal to the record's DTBs.

   It then **extracts from the recovery.img itself, the way sboot and the shim read it** (fix round 3,
   section 13), and checks:
   - the boot header as `pack-rom-ram.py` writes it: page 2048, every part inside the file, id = SHA1 of
     the parts, `SEANDROIDENFORCE` then zeros;
   - the kernel part byte-identical to the shim ELF's flat image;
   - the Image and the DTB taken at the shim's own linker symbols (`kernel`/`kernel_size`, `dtb`,
     `ramdisk`/`ramdisk_size`), every region inside the image and none overlapping;
   - no other arm64 Image header anywhere in the recovery.img, and no other valid FDT in the loader
     outside the Image.

   That Image must have the record's sha256; its embedded config the record's sha256 and the required
   options; and it must hold the pinned guard marker and the survey marker. That DTB must have the
   record's trial DTB sha256, and it is the one the DT checks compare.

   Fix round 4 adds (section 14), all needed for PASS (`--parent` is now required):
   - **pinned shim** (S15): the flat loadable image, `uniLoader.o` and `shim-out/.config` must match
     `PINNED_SHIMS`. `arch_load_kernel`'s GOT copy-length operands (decoded adrp + ldr) must equal the
     ELF's `kernel_size` and `ramdisk_size`, and every GOT word must be 0 or a linker symbol value;
   - **pinned parent** (S20): the recovery.img is the parent's size; its header differs from the parent
     only in the kernel size and the id; its ramdisk/second/dt parts are the parent's; every part's
     padding is zero;
   - **ramdisk and handoff FDT** (S16): the shim's ramdisk must be a pinned one (`PINNED_RAMDISKS`,
     build-60 `2ff23fe1`, 404127 bytes) and the record's. The handoff FDT is then computed by compiling
     the shim's `ramdisk_handler_patch_dtb()` sequence on the shim's own libfdt sources
     (`fdt_open_into` into a zeroed `fdt_buf`; size from the ELF symbol, cross-checked against
     `CONFIG_FDT_BUF_SIZE`; then `/chosen` `linux,initrd-start`/`-end`). The patch must succeed, the
     handoff FDT must equal the embedded DTB plus exactly those two properties with the expected
     values, and both digests are reported;
   - **record types and dtc** (S19): every record field is type-checked before use; dtc runs under a
     timeout and its failure is a controlled FAIL.

The guard branch keeps the existing `CONFIG_SCSI_UFS_CROWNLTE_DIAGNOSTIC_RO` option
(`/mnt/ssd/ufsq/drivers/ufs/host/Kconfig:155`), which the required options include. The pinned commit and
marker are what tie the guard to the packed Image.

| DTB | sha256 |
|---|---|
| trial `exynos9810-crownlte-romram-v23a-int16-mm0a.dtb` | `3aeba28fa6e2299dd018d5da1504c4490723ac9564c6ea8d24a3e70c85780491` |
| reference `exynos9810-crownlte-romram-v23a-int16-mm0a-ref.dtb` (int14 trial + fw-path, never packed) | `227286c65305eb3864ecc4c1f55a3dc4e2428da614b1023fadb94bec29ac3e27` |

Result, build stage (`/mnt/ssd/mm0a-tools/dt-check-r2.log`; abridged: the per-property item 5 and
item 6 lines are merged, and the reg line is annotated in hex):

```
PASS  raw node set: reference + exactly /pd-survey (added ['/pd-survey'], removed [])
PASS  every common-node property byte-identical except /model
PASS  memory reservation block identical
tree diff (ref -> trial), 6 properties:
   /pd-survey/compatible: None -> "crownlte,exynos9810-pd-survey"
   /pd-survey/crownlte,survey-count: None -> <0x08>
   /pd-survey/crownlte,survey-first-ms: None -> <0x3a98>
   /pd-survey/crownlte,survey-period-ms: None -> <0x3a98>
   /pd-survey/samsung,pmu-syscon: None -> </soc@0/system-controller@14060000>
   /pd-survey/status: None -> "okay"
PASS  item 3: only property difference is /pd-survey with exactly its six properties
PASS  item 4: trial /model is the brief's string
PASS  raw /pd-survey property set: ['compatible', 'crownlte,survey-count', 'crownlte,survey-first-ms', 'crownlte,survey-period-ms', 'samsung,pmu-syscon', 'status']
PASS  item 5: samsung,pmu-syscon resolves to /soc@0/system-controller@14060000
PASS  item 5: target compatible = ['samsung,exynos9810-pmu', 'samsung,exynos7-pmu', 'syscon']
PASS  item 5: target reg -> 335937536+65536            (0x14060000 + 0x10000)
PASS  item 5: target has no clocks / resets / hwlocks / power-domains; status None
PASS  item 6: UFS node ['/soc@0/ufs@11120000'] has crownlte,read-only-diagnostic
PASS  item 6: no 'ref_clk' / 'ref-clk-freq' string in the DTB
PASS  item 6 config: SCSI_UFS_CROWNLTE_DIAGNOSTIC_RO=y, SCSI_UFS_BSG and CHR_DEV_SG not set, EXYNOS9810_PD_SURVEY=y
PASS  only the mm0a trial DTS includes the survey dtsi
NOT RUN: pack checks (--record, --recovery)
mm0a-dt-check: PARTIAL (build-stage checks passed; pack checks not run)
```

The trial `/model` is exactly the brief's string; the reference keeps int14's. These FAIL:
- Sol's R1 mutated DTBs: `dt-empty-node` on the node set; `dt-mutation` on the node set, the memory
  reservation block and item 3;
- R2 `broken-phy.dtb` (only `/soc@0/phy@11100000:phandle` changed) on the common-node value compare;
- R2 `bad-reserve-offset.dtb` as malformed, in milliseconds.

This build's own record with its Image and DTB, in a synthetic recovery.img, FAILs on only two checks:
the guard commit is not pinned (none is yet), and the Image lacks the guard marker. Still open, all at
the pack: the pack-stage run on the real recovery.img, and the capture-script check.

## 7. Build

- `make O=/mnt/ssd/mm0a-out ARCH=arm64 LLVM=-18`.
- Config: int16's `31502178...` (`/mnt/ssd/int16-out/.config` = `crownlte-int14.config`) plus
  `CONFIG_EXYNOS9810_PD_SURVEY=y`, through olddefconfig. Result `86caa9c2b9bb2eb1198f6507b5da1860883df06b122f6dcaf49374e55d866471`.
  The whole delta is that one line (the dependencies SOC_EXYNOS9810, MFD_SYSCON and OF were already
  `=y`).
- rc 0. 73 warnings, all the pre-existing vendor bcmdhd ones. W=1 on `exynos9810-pd-survey.c`:
  0 warnings. A re-make compiles nothing.
- Round 0 Image `63e6c6371d7c1e4d0746208a3cecec035b99ff9647a12a02a52c42ffc7b5751f` (`fb97d5df9`).
- **Fix round 1 Image `847e31296b935e9d28979973d790368a066cc521399a5352e79dd348c8e0d874`**, Image.gz
  `bb6a72b44c4aa230a2fbbde6e2166180f4eaf119899b21e4dc5d10bb852959a6` (driver S7 change; incremental
  build rc 0, 0 warnings; W=1 on the file 0 warnings; a re-make compiles nothing; config unchanged
  `86caa9c2...`).
- System.map has `mmpd_subsys_init` (initcall level 4) and `mmpd_late_init` (7s).

This Image is not the pack Image: the pack needs the query-guard branch plus these commits (brief
section 7).

## 8. Host tests

`tools/testing/crownlte/mm0a-survey-test.sh` (from the tree; fix round 2 log
`/mnt/ssd/mm0a-tools/tests-r2.log`), **PASS**. Fix round 2 counts, which supersede the round 1 counts
listed below:
- `mm0a-eval-test.py`: 96 runs, 0 bad. That is 64 synthetic cases and 32 fixture/real runs: Sol R1's 19,
  Sol R2's 12 evaluator repros, and the real r7 capture;
- `r2-large-seq` under a 64 MiB limit: INCONCLUSIVE, no MemoryError;
- `mm0a-eval-fuzz.py`: 4000 mutated captures, 0 violations (section 12);
- `mm0a-dt-check-test.py`: 19 cases, 0 bad. These are the pack stage on synthetic recovery images, Sol's
  R2 DTB repros, and this build's own record and Image (FAIL only for the missing approved guard).

Round 1 suite contents, all still run:

- the forbidden-call grep (empty) and the regmap/syscon call set;
- the real driver in the host harness, 20 scenarios, 0 failed harness checks. The scenarios: normal,
  early lookup error with late retry, final, the six rejections, out-of-range DT config, a failed read,
  every domain toggling (144 changes, 18 lines), partial STATUS, CONFIG/STATUS mismatch, decon
  absent/unbound, reboot during the periodic phase (then a requeue attempt is refused), **a reboot
  between notifier registration and the first enqueue** (the enqueue is refused, nothing stays pending),
  no node, disabled node. Each scenario's output, wrapped in a synthetic READY-only capture, gets the
  expected result from `mm0a-eval.py`;
- `mm0a-eval-test.py`: 81 runs, 0 bad. They are 61 synthetic cases, Sol R1's 19 reproduction fixtures
  (`tools/testing/crownlte/mm0a-fixtures/`, xz) and the real int16-sleepu-r7 capture (`$MM0A_R7`, when
  present; FAIL for its probe/start). See section 11 for the fixture results;
- `changes-memory` under a 64 MiB address-space limit: FAIL, no MemoryError;
- DT regressions on the committed DTBs: PARTIAL for the trial DTB without pack inputs, FAIL for Sol's
  two mutated DTBs, FAIL for the binding without the guard commit.

The round 0 synthetic cases, all kept, cover console/logcat copies and replayed frames,
  capture gaps (one part / whole samples / truncated capture / lost s=0), the early-lookup error with a
  late retry (success, final, late record lost), CONFIG/STATUS mismatches (reported; kernel verdict or
  `!` disagreeing with raw = FAIL), the 144-change set split into 18 lines, a lost change part, an
  unsplit line over 900 bytes, 9 entries on a line, kernel/host `stable=` disagreement, unknown and
  duplicate records, a wrong pidx, no held-window sample, probe/start frames, nonzero heartbeat
  counters, UFS progress, fault frames (and `DEBUG:` not counted), missing vehicle records,
  runner/static outcomes.

`mm0a-eval.py` on the real int16-sleepu-r7 capture (a probe+start run, no survey) gives FAIL for the
probe/start frames and nonzero heartbeat counters, as it should. Its held, snapshot, heartbeat,
timer and deadline frames parse, its kmsg timestamps never step back more than 50 ms, and its PID1
clocks agree with the kmsg timestamps within a few ms. Its 34 splice-lost frames (5 gaps, device
counters `kmsg_lost=0 cache_dropped=0`) would now make a run INCONCLUSIVE by themselves.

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
7. **Heartbeat scope (item 5):** every heartbeat in the capture is checked for the probe/start
   counters, not only those up to the deadline (a superset). Malformed heartbeats, or `ready` going from
   1 back to 0, are INCONCLUSIVE; they are not FAIL because they show no probe.
8. **"≈420000":** within ±5000 ms; outside that range is INCONCLUSIVE.
9. **UFS probe progress:** any `scsi host`, `ufshcd`, `UFS probe bind` or `11120000.ufs` frame after
   the held record, other than a repeat of the held record itself.
10. **Internal inconsistencies** (a kernel verdict or `!` disagreeing with its own raw values, a wrong
    phase/pidx, time or seq going backwards, a duplicate record, a malformed change set) are treated
    as "an `mmpd-survey:` frame outside section 5", that is FAIL.
11. **The reboot notifier stays registered after the last sample.** Unregistering from the work could
    deadlock against a reboot chain that is waiting in `disable_delayed_work_sync()` for that work.
    Disabling idle work is harmless.
12. **Header comments** were added to the dtsi (SPDX and a short note); the DTB content is exactly the
    brief's (section 6).

## 10. Before the run

1. Once `crownlte-ufs-query-guard` is approved, merge these commits onto it and rebuild with the same
   config delta (the guard keeps `CONFIG_SCSI_UFS_CROWNLTE_DIAGNOSTIC_RO`).
2. Rebuild the two DTBs at the merged commit; rerun `mm0a-survey-test.sh` and the forbidden-call grep.
3. Pin the approved guard commit in `PINNED_GUARDS` (`mm0a-build-record.py`) by a reviewed commit. If
   the merge changes the survey driver blob, pin the reviewed blob too. Make the build record from the
   clean merged tree (`mm0a-build-record.py`, section 6) and record its sha256 in PROVENANCE.
4. Sol review, then pack (`pack-rom-ram.py`, build-60 ramdisk, the pinned parent). Review the pack's shim
   build and pin it (`PINNED_SHIMS` in `mm0a-build-record.py`: the flat image sha256 -> `uniLoader.o` and
   `shim-out/.config` sha256) by a reviewed commit. Then run:

   ```
   mm0a-dt-check.py --record <D>/record.json --recovery <pack>/recovery.img
       --shim-elf <pack>/shim-out/uniLoader.o --parent <packer parent> [--shim-src <pack>/shim-src]
   ```

   with `--trial`/`--ref` from `<D>`. Only `mm0a-dt-check: PASS` (exit 0) clears the static item;
   `PARTIAL` does not. Record the reported handoff FDT sha256 in PROVENANCE.
5. The capture-script check (READY-only: contains `CROWNLTE-UFS-READY-1`, not `CROWNLTE-UFS-PROBE-1` or
   `CROWNLTE-ROMRAM-START-1`; it must keep the s1b-r5 `capture.log` lines `open`, `READY sent`, `drop ...
   (total N)`, `done bytes=`), then `run-trial.sh <pack-dir> 470 <pack-dir>\ready-capture.ps1`. With the
   current serial reader a run with any splice loss is INCONCLUSIVE (section 12); the clean-capture work
   on the PC serial reader should land first.
6. Judge with `mm0a-eval.py` (section 4), passing the runner status and version and `--capture-log`.

## 11. Fix round 1 (GPT-6.2-Sol R1, high: CHANGES)

Sol confirmed the driver's hardware access as read-only: the `nm -u` imports, all 32 offsets against
the CAL tables, the syscon path side-effect free for this DT, the DTBs rebuilt byte-identical, and the
config delta exactly one line. The blockers were in the host evaluator. Each of Sol's reproduction
fixtures (`/mnt/ssd/sol-mm0a-r1/`) is now a regression case (`mm0a-fixtures/`, run by
`mm0a-eval-test.py`).

| Item | Finding | Fix | Regression |
|---|---|---|---|
| S1 (blocker) | Capture loss could hide a probe or fault: a removed probe frame (seq gap) and missing heartbeats after 30 s both PASSed; gaps were only notes and `kmsg_lost`/`cache_dropped` were ignored. | Gap accounting from seq 0 (section 4 "Capture loss"): a gap is accounted for only by exactly the missing survey records between the present ones; anything else is INCONCLUSIVE. Device-side loss counters are INCONCLUSIVE. Heartbeat coverage holes over 20 s through the deadline are INCONCLUSIVE. Serial splices: one clean copy kept; an unsettled survey/vehicle frame counts as lost; probe/start/fault text in any copy or unsequenced line is a FAIL. The six-of-eight rule still holds when the loss is only survey records. | `hidden-probe-in-gap`, `last-heartbeats-missing`, `lost-counters-detected-no-seq`: INCONCLUSIVE; `contradictory-duplicate-probe`: FAIL; `missing-two`: PASS (gaps 13-14, 16-17 accounted for); `missing-three`: INCONCLUSIVE; 9 new synthetic S1 cases |
| S2 (blocker) | READY and deadline evidence could be out of order; the timer payload was trusted and the kmsg timestamp discarded; duplicate heartbeat keys passed. | Ordered held -> PID1 -> snapshot chain; first `ready=1` before the deadline records; timer event=2 (errno 0, clock_sample_valid 1) after the survey's `done`, then the restart request; kmsg timestamps kept and checked along seq (50 ms); timer and heartbeat `elapsed_ms` checked against kmsg time since the PID1 frame (5 s). A heartbeat key twice is malformed (INCONCLUSIVE), and a FAIL if any copy is nonzero. | `ready-only-after-deadline`, `deadline-before-survey`, `early-actual-timer`: INCONCLUSIVE; `ready-counter-duplicate`: FAIL; 7 new synthetic S2 cases |
| S3 (blocker) | PASS did not establish cadence or that all reads happened: eight periodic samples stamped 15 s, or six samples with `samples_logged=8 periodic=6 reads=256`, passed. | Completion totals per path (10/8/320 or 9/8/288, candidate counts adding up): FAIL otherwise. Per-pidx boottime windows: more than 20 ms early is a FAIL; more than 2 s late is untimed; at least 6 timed periodic samples are needed, and the held-window sample must be timed. Each sample's `t_ms` within 2 s of its kmsg timestamp. This also catches samples clustered after a long stall: the driver queues an overdue sample with no delay. | `periodics-all-at-15s`, `six-samples-only-kernel-summary`: FAIL; 5 new synthetic S3 cases (clustered, one late, early, short totals, short reads) |
| S4 | The DT checker compared properties only (an extra empty node passed) and said PASS with the pack checks skipped. The guard was not bound to the Image. Runner success without a version was accepted. | Raw node-set, per-node property-name and memreserve comparison; `PARTIAL` (exit 3) unless every pack-stage input is given; pack binding: guard and survey commit ancestry, clean tree, build-dir source, Image sha256, guard and survey strings in the Image, build `.config` (section 6). The evaluator requires `--runner-version` with runner success. | `dt-empty-node`, `dt-mutation`: FAIL; binding without the guard: FAIL; `no-runner-version`: INCONCLUSIVE |
| S5 | `node=/different` passed; `changes part=1/10000000 total=80000000` raised MemoryError under 64 MiB. | Exact node path required; every number bounded in the regex (s single digit, at most 8 entries a line, part/total limited) and checked against the path maximum (144 in 18, or 128 in 16) before any use. | `bad-target-name`, `changes-memory`, `oversized-changes`: FAIL; `changes-memory` under `ulimit -v 65536`: FAIL, no MemoryError; 4 new synthetic S5 cases |
| S6 | One missing sample disabled the whole change cross-check. | Per-transition comparison wherever both endpoints are observed; across a missing sample the host shows the observation interval and checks that the kernel's entries chain between the observed values; every kernel entry is checked against the observed endpoints. | 3 new synthetic S6 cases |
| S7 | A reboot between the notifier's registration and the first enqueue could leave the first timer pending (the stop flag prevented the read, not the timer). | `disable_delayed_work_sync()` in the terminal reboot notifier: a later `queue_delayed_work()` is refused (`kernel/workqueue.c:4567`). | harness scenario `early-reboot` (first enqueue refused, nothing pending, 2 samples); `reboot` also checks that a later requeue is refused |
| Note | s=0 cannot by itself attribute the state to the bootloader. | Doc ("What s=0 shows") and the evaluator's label: "state at subsys_initcall (after earlier kernel init; not by itself the bootloader hand-off)". | in every report |

Sol's `no-runner-version` and `two-errors-actual-negative-metadata` captures are byte-identical to
`baseline`; they test the outside-capture metadata. They run with no runner version (INCONCLUSIVE),
and with `--runner fail --static fail` (FAIL; both problems reported). Sol's `r5`/`r7` logs are the
round 0 evaluator's output on those real captures. r5 (`r5-serial-ready.bin`, an older vehicle) is
INCONCLUSIVE and r7 is FAIL, both kept as regression runs.

**Consequence for real runs.** On the real r7 capture the serial reader lost 34 frames in 5 splices,
while the device counters show no loss. Under S1 such a capture can no longer PASS: an unaccounted
splice could have swallowed a fault report. A real MM0a run with similar splice loss is therefore
INCONCLUSIVE, and the remedy is a cleaner capture (or a rerun), not a looser evaluator.

**Fix round 1 build.** The Image changed only by S7: `847e3129...` (section 7). The DTBs did not change
(trial `3aeba28f...`, reference `227286c6...`). The forbidden-call grep is still empty. The imports
differ from round 0 only by `disable_delayed_work_sync` replacing `cancel_delayed_work_sync`.

(Superseded in round 2: the S1 row's "accounted for" gaps. No gap is cleared any more, so `missing-two`
is now INCONCLUSIVE; see section 12.)

## 12. Fix round 2 (GPT-6.2-Sol R2, high: CHANGES; host tools only)

Sol confirmed the driver side: `disable_delayed_work_sync` is correct (S7), the forbidden-call scan is
empty, the config delta is one line, and the hashes match. The driver, the DT and the Image are
unchanged in round 2 (Image `847e3129...`, DTBs `3aeba28f...`/`227286c6...`, rebuilt byte-identical).
Every R2 reproduction (`/mnt/ssd/sol-mm0a-r2/`) is a regression case: the 12 evaluator captures as
`mm0a-fixtures/r2-*.bin.xz` in `mm0a-eval-test.py`, and the DTBs and binding repros in
`mm0a-dt-check-test.py`.

**Gap ruling (owner and Sol).** Every unexplained gap and every reported device-side loss stays
INCONCLUSIVE. A gap may be cleared only with independent evidence that every missing seq was a survey
record *and* that the transport deletes whole frames only. This capture path also splices frame
contents, so nothing is cleared until proven; the clean-capture work on the PC serial reader is
separate.

| Item | Finding | Fix | Regression |
|---|---|---|---|
| S8 (blocker) | Survey gap accounting cleared unrelated loss: `sample-gap-too-early` gave the missing 30 s sample a gap that an intact 17.194 s heartbeat follows (PASS); `sample-no-gap-elsewhere` passed with a whole sample absent from an interval with no missing seq. | Accounting removed: every gap (intervals from seq 0) is INCONCLUSIVE, and every absent mandatory survey record is INCONCLUSIVE, gap or not. A diagnostic gives each absent record its eligible gap slots by print order and by its sample's time window (the frames around the slot must allow the due time), or "no eligible slot". | `r2-sample-gap-too-early` (p1/3, p2/3: no eligible slot), `r2-sample-no-gap-elsewhere`, `r2-sample-with-no-gap`: INCONCLUSIVE; R1 `missing-two`: INCONCLUSIVE |
| S9 (blocker) | A visibly spliced frame counted as intact: seq 12 (a truncated `WARN` prefix plus an embedded header) had no clean copy but was kept because its prefix was not survey/vehicle text. | Every unresolved splice or conflict is lost whatever its prefix. A clean copy is accepted only with every other copy a splice of the same identity (prio, timestamp, flag) whose pre-splice text is a prefix of it. Splice markers now also cover `L;`/`P;` line starts, kmsg dictionary keys, and any byte outside printable ASCII (`/dev/kmsg` escapes all of those). | `r2-noncritical-splice`: INCONCLUSIVE (seq 12 lost) |
| S10 (high) | Pack PASS could clear a guardless Image: the pre-guard Image passed with `--guard-commit e98ad47f0 --guard-string 'mmpd-survey: pmu-target ok node='`. | `--guard-commit`/`--guard-string` removed. Guard commit and marker pinned in `mm0a-build-record.py` (changed only by commit; empty until the guard is approved), and the survey driver blob pinned too. A trusted build record binds source revision, the Image, the Image's embedded config (IKCONFIG) and both built DTBs. The pack check extracts the Image and the DTB from the actual recovery.img and compares them (section 6). | binding-guardless and binding-negative equivalents FAIL, plus 12 more synthetic pack cases (one positive, with a test guard pinned in-process only) and the real build's record (FAIL only for the missing guard) |
| S11 (high) | Only property names and `tree()` values were compared: a PHY phandle changed 0x10 -> 0x9000 (DWC3 `phys` left dangling) passed. | Every property of every common node compared byte for byte; only the root `/model` is exempt (Sol verified the genuine pair has no other difference). | `broken-phy.dtb`: FAIL (`/soc@0/phy@11100000:phandle`), also when packed |
| S12 (high) | Malformed input crashed or passed: `pidx=-` on a periodic sample (ValueError); seq 1000000000 (MemoryError under 64 MiB); `cache_dropped=²` and a 4500-digit timer (ValueError); `clock_sample_valid=10` passed. | Every pattern ASCII-only (`re.A`) with bounded field widths; a frame header with out-of-range fields is malformed (INCONCLUSIVE); seq above 10^7 rejected; gaps kept as intervals; an invalid sample stops being processed; the timer record full-matches; heartbeat values ASCII digits only. | `r2-periodic-dash`: FAIL; `r2-large-seq`: INCONCLUSIVE (also under `ulimit -v 65536`); `r2-unicode-heartbeat`, `r2-wide-timer`, `r2-malformed-timer-validity`: INCONCLUSIVE; 2 synthetic cases |
| S13 (medium) | Two identical `G2D:s0=on->s1=off@2100` entries with `total=2` passed. | Duplicate (domain, from-sample) change entries are FAIL. | `r2-duplicate-transition`: FAIL; 1 synthetic case |
| S14 (medium) | A DTB with `off_mem_rsvmap` at EOF hung the checker. | Bounded FDT parse: header offsets and sizes checked against the declared and the actual size, every scan bounded, structure tokens and string offsets validated; a malformed DTB is a FAIL. | `bad-reserve-offset.dtb`: FAIL in milliseconds |
| also | `unsequenced-ufs-progress` (a bare `scsi host0: ufshcd` line) passed; `preheld-seq-gap` (seq 0 missing). | UFS probe progress text in any unsequenced line or frame copy is a FAIL (except the held record); seq-0 loss is a gap. | `r2-unsequenced-ufs-progress`: FAIL; `r2-preheld-seq-gap`: INCONCLUSIVE |

**Further hardening from the fuzz pass.** The fuzzer's first runs found PASSes on altered vehicle frames.
A heartbeat with a renamed key, or with text cut out of it, passed because only the keys used were
checked. Junk in the kmsg header flag field also passed. Now:
- the vehicle records must be their exact build-60 texts;
- heartbeats must match the full build-60 field grammar (all 35 real r7 heartbeats do), and their
  constant fields must be identical across the run (true for r7);
- the header flag must be `-`, `c` or `+` (r7 has `-` and `c`).

**Fuzz pass** (`mm0a-eval-fuzz.py`, in the suite). Each case applies 1 to 3 random mutations to an
accepted capture: truncate, delete a line, duplicate a line, splice two lines, swap, insert junk
(NUL, invalid UTF-8, Unicode digits, `;`, `,`, 40 digits, a frame header, `L;`, `WARN`), substitute a
digit, cut a byte range, move a block, or add a conflicting frame copy. The two bases are Sol's R1
baseline (subsys path) and a synthetic late-retry capture.

An independent classifier compares each result's sequenced frames to its base:

| Class | Meaning |
|---|---|
| identical | the same frames |
| redundant-splice | extra copies with a splice marker, the same identity and a consistent prefix |
| digit-substitution | a frame replaced by a same-length one differing only in digits |
| free-text-edit | an in-place edit of a non-survey, non-vehicle frame |
| changed | everything else |

Invariants: never PASS on "changed"; no crash; no case over 10 s; a 1 GiB address-space limit.

| Run | Cases | Violations | PASS by class | Other results | Slowest |
|---|---|---|---|---|---|
| seed 20261119 (in the suite) | 4000 | 0 | identical 1786, redundant-splice 79, digit-substitution 12 | INCONCLUSIVE 1981, FAIL 142 | 6-7 ms |
| seeds 1, 2, 3 | 3 x 5000 | 0 | digit-substitution 21 / 26 / 26, redundant-splice 91 / 80 / 89, rest identical | | 8 ms |

There were no crashes and no hangs. The digit-substitution PASSes are well-formed value changes the
evaluator cannot tell from genuine ones: a kmsg timestamp's or `elapsed_ms`'s low digits within
tolerance, or the `cache`/`killed` heartbeat counters it does not judge. The USB serial link does not
flip digits; its observed failure mode is line splicing, which leaves a marker, a conflicting copy or a
gap. The FAIL results on "identical" frames come from hazard text created in console/logcat copies
(conservative).

**Residual, stated plainly.** A corruption that rewrites a single-copy non-survey frame in place, keeps
printable ASCII and leaves no marker, conflicting copy or gap cannot be detected from the capture. No
such case reached PASS in the 19,000 fuzz cases (free-text-edit PASS: 0), because junk carrying a
marker or a non-printable byte makes the frame lost. A real splice joins two lines, so it leaves a
marker or a seq gap.

## 13. Fix round 3 (GPT-6.2-Sol R3, host tools only)

Sol's R3 was cut off by the reviewer platform's content filter; that is not a finding. Before stopping, it
confirmed that the R2 capture fixtures return FAIL/INCONCLUSIVE as expected, and named two suspected
gaps. Both were real. The driver, the DT and the Image are unchanged (`847e3129...`; DTBs `3aeba28f...`
and `227286c6...`).

| Item | Finding (verified) | Fix | Regression |
|---|---|---|---|
| P1 | Frame copies were compared on prio, timestamp and text only. The frame pattern did not capture the kmsg flag (`-`, `c`, `+`) or extra header fields, so a `c`/`+` copy and a `-` copy of the same text were one identity. | Copy identity is every header field (prio, timestamp, flag and any extra fields) plus the text. Copies that differ in any of them conflict, so the seq is lost (INCONCLUSIVE). A splice is accepted beside its clean copy only with an equal header. A survey or vehicle frame copy must have flag `-` and no extra fields (all 126 of the real r7 capture do; `c` occurs only on other frames), else that copy is unclean. The fuzzer gained a flag mutation (in-place flip, or an added copy with another flag or a `caller=` field). | `r3-flag-conflict-survey`, `r3-flag-conflict-heartbeat`, `r3-flag-splice`, `r3-field-conflict`, `r3-flag-c-on-survey-all-copies`: INCONCLUSIVE; `r3-flag-consistent-continuation` (both copies of a non-survey frame with `c`): PASS |
| P2 | The pack check searched the loader for an arm64 header and an FDT anywhere, without verifying that those are what the shim loads. | The shim's own view. `pack-rom-ram.py` puts `shim-out/uniLoader` (objcopied from `uniLoader.o`) in the boot kernel part. The shim's `_start` takes the `kernel`, `dtb` and `ramdisk` section symbols and copies `kernel_size`/`ramdisk_size` bytes, absolute linker symbols (`shim-src/arch/aarch64/start.S`, `load-kernel.c`, `linker.lds.S`). The check takes `--shim-elf` and verifies the boot header as the packer writes it (page 2048, parts inside the file, id = SHA1 of the parts, `SEANDROIDENFORCE` then zeros). It requires the kernel part to be byte-identical to the ELF's single PT_LOAD, and the symbols to equal their sections; `kernel_size`/`ramdisk_size` must be absolute. All regions must lie inside the image and none may overlap. The Image and DTB are extracted at exactly those offsets and sizes; the DTB region must be one FDT of exactly its size. Any other arm64 Image header anywhere in the recovery.img, or any other valid FDT in the loader outside the Image, is a FAIL. The boot image's own sboot DT part is not the shim's input and is not counted. The signature search only detects decoys now. | 12 new pack cases on synthetic shim ELFs built to the shim's linker layout: decoy Image in the loader, decoy after the boot parts, a record-matching decoy while the shim loads another Image, boot kernel size past EOF, `kernel_size` past the flat image, `.dtb` overlapping `.kernel`, symbol/section disagreement, a loader that is not the ELF's flat image, a bad id, no trailer, an oversized dtb region, a second FDT in rodata; all FAIL. The **real int16-sleepu-r12 pack** (`recovery.img` + `shim-out/uniLoader.o`): every check passes, and the extracted Image and DTB equal its manifest's (`kernel` +0xb000, 33677320 bytes; `dtb` +0x202a000, 61536 bytes). |

**Results.**

| Run | Result |
|---|---|
| `mm0a-survey-test.sh` (`/mnt/ssd/mm0a-tools/tests-r3.log`) | PASS |
| `mm0a-eval-test.py` | 102 runs, 0 bad (64 synthetic, 38 fixture/real) |
| `mm0a-dt-check-test.py` | 31 cases, 0 bad |
| Fuzz, seed 20261119 | 4000 cases, 0 violations (PASS: identical 1653, redundant-splice 60, digit-substitution 14) |
| Fuzz, seeds 1, 2, 3 | 3 x 5000 cases, 0 violations |

No fuzz run crashed or hung, and the slowest case took 6 ms. This build's own record and Image, in a
synthetic shim and recovery.img, still FAIL only for the missing approved guard.

## 14. Fix round 4 (GPT-6.2-Sol R4: CHANGES; host tools only)

Sol resolved R3 P1 (flag and extra-field conflicts) and P2 (payload location in the genuine r12 shim; Sol
read `pack-rom-ram.py`, `start.S`, `load-kernel.c`, `linker.lds.S` and the linked instructions: Image at
+0xb000, input DTB at +0x202a000; hashes match). The driver, the DT and the Image are unchanged
(`847e3129...`; DTBs `3aeba28f...`/`227286c6...`). Sol's reproductions (`/mnt/ssd/sol-mm0a-r4/`) are
regression cases: the captures as `mm0a-fixtures/r4-*.bin.xz` in `mm0a-eval-test.py`, and the shim, header
and record repros in `mm0a-dt-check-test.py`, on synthetic packs and on the real r12 pack bytes.

| Item | Finding | Fix (ruling) | Regression |
|---|---|---|---|
| S15 (high) | The linked r12 `arch_load_kernel()` takes its copy length from a GOT word. Shortening that word by 4096 (both loader copies, id recomputed) passed with the original Image/DTB, because the ELF metadata decided the extracted bytes. | **Pinned shim** (ruling): `PINNED_SHIMS` maps the reviewed MM0a pack's flat-image sha256 to its `uniLoader.o` and `.config` sha256 (empty until that shim is built and reviewed, so no pack passes before). The pack's kernel part must equal the pinned flat image byte for byte. **Plus** a decoder for `arch_load_kernel`'s adrp + ldr GOT loads: the loaded copy-length operands must be exactly {`kernel_size`, `ramdisk_size`} of the ELF, and every GOT word must be 0 or a linker symbol value. On the real r12 shim the decoder finds the `kernel_size` slot loaded twice (copy and cache clean) and the `ramdisk_size` slot twice. | real r12 with the GOT copy length 4096 short: FAIL (stray GOT word, operands); synthetic: shim not pinned, GOT length short with the shim pinned to it, GOT length swapped to another symbol: FAIL |
| S16 (high) | The handoff DTB was unbound: the shim patches the FDT (`main/boot.c`, `boot-fdt.c`, `drivers/ramdisk-handler.c`: `/chosen` `linux,initrd-end` from the embedded ramdisk size). | **Ramdisk bound** (ruling): `PINNED_RAMDISKS` (build-60 `2ff23fe1`, 404127 bytes). The build record now carries `ramdisk_sha256`/`ramdisk_size` (`--ramdisk`, default build-60), and the shim's ramdisk must equal both. **Handoff FDT computed and reported**: the shim's sequence compiled on the shim's own libfdt sources. The `fdt_buf` size comes from the ELF symbol and must equal `CONFIG_FDT_BUF_SIZE`; `CONFIG_RAMDISK_ENTRY` comes from the pinned `.config`. The patch must succeed, the result must be the embedded DTB plus exactly `linux,initrd-start`/`-end` with the expected u64 values, and the initramfs must lie below the loader and the kernel. Both digests are printed. **Cross-validated**: for r12 the model gives `c64bc54e...` (ramdisk 404127) and `59f1704a...` (404191), the two digests Sol computed independently. | real r12: handoff FDT `c64bc54e...` reported and checked; synthetic: unpinned ramdisk, record naming another ramdisk, `fdt_buf` too small (patch fails), `.config` FDT_BUF_SIZE != linked `fdt_buf`: FAIL |
| S17 (medium) | Altered vehicle records vanished from the evidence: a changed initial heartbeat prefix (28 -> 27 heartbeats) still passed; a second event-2 timer with `errno=5 clock_sample_valid=0` passed (only the first was validated); build-60's event-3 and restart-returned records passed with runner success. | Exact heartbeat cadence (heartbeat k at 15 s x k, all 28 up to the deadline; heartbeat 0 `ready=0` right after the snapshot); a `crownlte-diag:`/`mmpd-survey:` prefix not at the record start is malformed; every timer event validated, only events 1 and 2, each at most once; the deadline record at most once; any build-60 restart-path record is INCONCLUSIVE. **End-of-capture boundary**: `--capture-log`, the READY-only script's own `capture.log` (section 4), required for PASS. The real s1b-r5 `capture.log` satisfies it: one open, drop total 349437 == file, port gone, done. | `r4-initial-heartbeat-prefix-altered`, `-whitespace-prefixed`, `r4-duplicate-invalid-deadline-timer`, `r4-restart-returned`: INCONCLUSIVE. `r4-truncated-trailing-timer`: INCONCLUSIVE without a log, or with a log whose total exceeds the file. Synthetic: no log, two opens, timer-ended capture, port not gone, PROBE in the log (FAIL), a middle heartbeat altered, initial heartbeat displaced, event 3 + restart returned, deadline twice. Real s1b-r5 capture + log: boundary accepted |
| S18 (medium) | A detected contradiction still PASSed (`stable=yes` -> `no` gave CROSS-CHECK MISMATCH and exit 0); a zero-prefixed duplicate timestamp collapsed into the original. | Any contradiction between the observed samples and the kernel summary is INCONCLUSIVE. Copy identity keeps every header field as spelled, and a leading zero is a malformed header (kmsg never prints one). | `r4-candidate-stable-altered`, `r4-timestamp-zero-prefixed-copy`: INCONCLUSIVE; 2 synthetic cases changed from PASS to INCONCLUSIVE |
| S19 (medium) | A 180 KB sequenced digit line timed out (unbounded splice search); a record with `guard_commit: []` raised TypeError. | Frame lines over 4096 bytes are malformed before any regex; the splice pattern uses bounded quantifiers (linear); record field types are validated before use (`record_type_errors`); dtc runs under a timeout and a dtc failure is a controlled FAIL. | `r4-long-record`: INCONCLUSIVE in milliseconds (synthetic: asserted < 5 s); `guard_commit` list and `image_size` string records: FAIL without a traceback; a failing dtc: FAIL |
| S20 (medium) | Header validation was partial: a zeroed `kernel_addr` and nonzero kernel page padding passed. | **Pinned parent** (`PINNED_PARENTS`: `a8198be0`, the packer's `acpm-q-parent-delayed-ufs-recovery.img`; `--parent` required). The recovery.img is the parent's size; its header differs only in the kernel size (8..11) and the id (576..607); its ramdisk/second/dt parts are the parent's; all part padding is zero (`pack-rom-ram.py:88-111`). | real r12 with `kernel_addr` zeroed and nonzero kernel padding: FAIL; real r12 unchanged vs the real parent: every check passes; synthetic: `kernel_addr`, kernel padding, unpinned parent, dt part != parent's: FAIL |

**Documented residual (S18).** A valid-looking single-copy value change can still PASS, for example bits
31..4 of a raw register (Sol's `sample-raw-upper-nibble-altered`, kept as a PASS regression) or the low
digits of a timestamp. Nothing in the capture can tell it from the genuine value. Excluding it needs
independent capture-integrity evidence, such as the clean-capture work on the PC serial reader, not more
evaluator rules.

**Results.**

| Run | Result |
|---|---|
| `mm0a-survey-test.sh` (`/mnt/ssd/mm0a-tools/tests-r4.log`) | PASS |
| `mm0a-eval-test.py` | 125 runs, 0 bad (76 synthetic, 49 fixture/real) |
| `mm0a-dt-check-test.py` | 47 cases, 0 bad, including the real r12 pack positive and Sol's two real-byte repros |
| Fuzz, seed 20261119, with a new `vehicle` mutation class | 4000 cases, 0 violations |
| Fuzz, seeds 1, 2, 3 | 3 x 5000 cases, 0 violations |

The `vehicle` mutations alter heartbeat prefixes, shift a prefix, add invalid duplicate timers or a
restart-returned record, add zero-prefixed timestamp copies, and flip a kernel `stable=`. No fuzz run
crashed or hung; the slowest case took 6 ms.

This build's record and Image, in a synthetic shim and pack from a synthetic parent, FAIL only for the
missing approved guard (2 checks) and the unpinned shim.

## 15. Pack preparation: merged onto the approved UFS query guard (branch crownlte-mm0a-pack)

`crownlte-ufs-query-guard` was approved at HEAD `6f98cf1a5` (kernel code identical to `19b844229`; later
commits are model/docs only; Image `2a87dff9...`). Branch `crownlte-mm0a-pack` (worktree
`/mnt/ssd/mm0a-pack`, build dir `/mnt/ssd/mm0a-pack-out`) starts at `6f98cf1a5` and merges
`crownlte-mm0a-survey` (merge `af2a9abcc`; no conflicts; the MM0a files are byte-identical to the survey
branch and no UFS code differs from the guard HEAD).

| Commit | Content |
|---|---|
| `af2a9abcc` | merge of crownlte-mm0a-survey (through fix round 4, `12cf77464`) |
| `dd78dabb4` | pins: `PINNED_GUARDS` = `6f98cf1a5` (approved HEAD, named in the record) and `19b844229` (its kernel code); `PINNED_SHIM_SOURCES` = shim commit `bbea9590` with the packer's shim config `f2b33db7` |
| `f7e395b32`, `00be55239` | survey-branch fix (an unreadable recovery.img or shim ELF is a controlled FAIL) and its merge |
| (this section) | docs |

**Guard marker.** The pinned guard marker is `ufs diag guard: refused query: function`, a guard
format string compiled into the Image. The boot-time `ufs diag guard self-test: PASS` line prints only
after the UFS probes, so it never appears in a held MM0a run.

**Build** (`make O=/mnt/ssd/mm0a-pack-out ARCH=arm64 LLVM=-18`):
- **Config:** int16's `31502178` plus `CONFIG_EXYNOS9810_PD_SURVEY=y`, giving `86caa9c2`, the same as the
  survey branch. The guard uses the existing `CONFIG_SCSI_UFS_CROWNLTE_DIAGNOSTIC_RO=y`; its build
  config equals int16's.
- **Result:** rc 0 with the 73 pre-existing bcmdhd warnings only. W=1 on the survey driver gives 0
  warnings, and a re-make compiles nothing.
- **Image** `77371266fa0a36be64d0b6bf710539790874fa9542328b29f51e2fb220f7f875`; Image.gz
  `ac453feb845b530294febe5b6e7f0a5b78371a573aa17b55f14878297a27f548`.
- **Contents:** the embedded config equals `.config`. The Image holds the guard marker and the survey
  marker. The survey object is byte-identical to the survey branch build, and its imports are unchanged
  (`regmap_read` is the only hardware access). The forbidden-call grep is empty.
- **DTBs** (rebuilt by the build record against the merged tree, byte-identical to the survey branch):
  trial `3aeba28fa6e2299dd018d5da1504c4490723ac9564c6ea8d24a3e70c85780491`, reference
  `227286c65305eb3864ecc4c1f55a3dc4e2428da614b1023fadb94bec29ac3e27`.

**Tests on the merged tree.**
- **MM0a:** `mm0a-survey-test.sh` with `MM0A_DTC`/`MM0A_BUILD_DIR` set to the merged build: PASS (log
  `/mnt/ssd/mm0a-tools/pack-tests.log`).
  - The forbidden-call grep is empty, and all 20 harness scenarios pass.
  - The evaluator, the fuzzer (4000 cases, 0 violations) and the DT/pack tests (48 cases) pass.
  - The merged build's own record and Image, in a synthetic shim pack, FAIL only for the unpinned shim.
- **Guard host tests:**
  - `ufs-query-guard-test.sh` PASS: 268,501,009 checks, 5 allowed writes, 5/5 mutants killed;
  - `ufs-ro-guard-test.sh` PASS: 3,101,876 checks;
  - `ufs-devcmd-failstop-model.py` PASS: 10,325 states, 6/6 mutants.

  These match the approved guard's numbers (log `/mnt/ssd/mm0a-tools/pack-guard-tests.log`).

**Build record** (`/mnt/ssd/mm0a-tools/pack-record/record.json`, made from the clean HEAD `00be55239`):
- `guard_commit` `6f98cf1a5`, `tracked_changes` [], survey driver blob `45646d26`;
- Image `77371266...`, embedded config == build config `86caa9c2`;
- ramdisk build-60 `2ff23fe1`, 404127 bytes.

**DT/pack static check, up to the recovery.img.**
- **Build stage:** 22 checks pass, ending `mm0a-dt-check: PARTIAL`.
- **Record stage** (`check_pack` with the record and the pinned parent): every record check passes:
  - field types;
  - the record tool's sha256;
  - the pinned guard `6f98cf1a5`;
  - the pinned survey blob;
  - no tracked changes;
  - build-dir source;
  - embedded config;
  - trial/ref equal to the record.

  The first FAIL is the missing recovery.img ("pack input unreadable"), as expected.

The build-60 ramdisk and the parent `a8198be0` are pinned.

**Pending: the pack.** It waits for the new trial harness and the capture-script fix, both still in
review. At the pack step:
1. Build the pack with `pack-rom-ram.py` (shim `bbea9590`, its config, build-60, parent `a8198be0`,
   kernel from `/mnt/ssd/mm0a-pack-out`, DTB from the record).
2. Review the pack's shim build and pin it in `PINNED_SHIMS`: the flat image -> `uniLoader.o` and
   `.config` sha256. This cannot be done earlier, because every loader build embeds its build date in
   `VER_TAG`.
3. Run `mm0a-dt-check.py` with `--record`, `--recovery`, `--shim-elf` and `--parent`, and record the
   handoff FDT sha256.
4. Run the trial with the fixed READY-only capture script, and judge it with `mm0a-eval.py
   --capture-log`.

## 16. Final fix round (GPT-6.2-Sol pre-pack review on crownlte-mm0a-pack 607e4677d; host tools only)

Sol verified the merged pack branch:
- the merge is clean and the survey files are byte-identical;
- the UFS code equals `6f98cf1a5` = `19b844229`'s, and the config delta is exactly the survey option;
- IKCONFIG = `.config`, the survey objects are byte-identical, the markers are present, and the record
  hashes match;
- every pin; the suites (125 eval, 48 DT/pack, 19,000 fuzz); all R4 repros rejected; the handoff model
  reproducing both digests.

Fixed on `crownlte-mm0a-survey` and merged into `crownlte-mm0a-pack`. The pin commit `dd78dabb4` was
first cherry-picked onto the survey branch (`7ae45a3ec`) so that the fixes apply to the same files on
both branches. (Section 15, the pack preparation, is on `crownlte-mm0a-pack`.)

| Item | Finding | Fix | Regression |
|---|---|---|---|
| S21 (high) | Adding the loader pin invalidated the build record: `PINNED_SHIMS` lived in `mm0a-build-record.py`, whose sha256 the record carries. | Pack-time pins (`PINNED_SHIMS`, `PINNED_SHIM_SOURCES`, `PINNED_PARENTS`) moved to a new **`mm0a-pack-policy.py`**. Its sha256 is not part of the build record, but `mm0a-dt-check.py` prints it with every pack check, and it changes only by a reviewed commit (no command-line override). Build-time pins (guard, survey driver, initramfs) stay in the recorder and in the record. | `mm0a-dt-check-test.py`: copies of the tools, one record; before the loader pin, exactly one FAIL (the shim pin); the loader pin added to the copied policy file; the same record now gives PASS |
| S22 | The READY-only capture patch (capture agent) breaks the evaluator's `open` line contract. | The evaluator's grammar is unchanged. A placeholder test runs a `capture.log` and its serial capture from the patched script (`mm0a-fixtures/patched-capture.log.xz`, `patched-serial-ready.bin.xz`) through the evaluator once they exist, and requires no `capture log:` finding. Until then it is skipped with a message. | skipped: waiting for the patch (enabled since; section 17) |
| S23 (high) | A partial serial tail still PASSed with matching byte totals (`6,60`, or `...independent restart syscall retu` appended). | Any nonempty unterminated tail is INCONCLUSIVE before frame parsing. It is never parsed as a frame (still hazard-scanned). Both real captures, r7 and s1b-r5, end with a newline. | two synthetic cases (both of Sol's tails); the R3 flag fixtures regenerated with their final newline |
| S24 (medium) | The capture-log parser accepted unrelated evidence (READY after the drop; `capture state file does not exist` as the only post-drop evidence) and turned an additive `PROBE=0` diagnostic into a FAIL. | READY must lie between the successful open and the drop. The disappearance must name the opened COM port. PROBE/START is classified only from explicit send records (`<NAME>[ + <NAME>] sent at <t>s`). | READY after the drop, unrelated "does not exist", another COM port: INCONCLUSIVE; `PROBE=0` diagnostic: PASS; explicit `PROBE + ROMRAM-START sent`: FAIL |
| S25 (low) | `CONFIG_FDT_BUF_SIZE=invalid` raised ValueError after the pin check had rejected the config. | The shim config is read and hashed once. Handoff validation stops when the shim source/config pin fails (a NOTE says so). Config I/O or parse errors are a controlled FAIL. | invalid value with the config pinned: "shim config unparsable" FAIL; with the config unpinned: pin FAIL, no handoff model, no traceback |

**What equal byte counts prove (S23).** `total == done == file size` in `capture.log` proves only that
the host saved every byte it received; it says nothing about what the phone sent after the last
complete line. Build-60's independent timer requests the reboot immediately after notifying PID1. So
a successful reboot (the runner's success and the port disappearing) cannot by itself establish that
the deadline records were delivered. They count only as complete sequenced frames in the capture,
and a capture that ends inside a line is INCONCLUSIVE.

## 17. S22 fixtures (patched READY-only capture script)

The capture agent supplied the S22 pair from revision 2 of the READY-only capture patch
(`capture-loss-ready-capture.patch`). It comes from a fake-port run shaped like s1b-r5 and uses
`baseline.bin` as the stream (60,086 bytes). The files were checked against the capture agent's
`SHA256SUMS` and `SHA256SUMS.uncompressed`:

| File | sha256 (xz) | sha256 (uncompressed) |
|---|---|---|
| `mm0a-fixtures/patched-capture.log.xz` | `26985f601d44f2b4…` | `0ed7af6671ffb78f…` (612 bytes) |
| `mm0a-fixtures/patched-serial-ready.bin.xz` | `346d3f6b85829b82…` (= `baseline.bin.xz`) | `e8987e30337c9d9d…` (60,086 bytes) |

The patch adds only `capx: ` lines. The evaluator's grammar is unchanged and ignores them. The S22
test is now enabled and needs these files: if they are missing, the suite FAILs instead of skipping.
Cases:

- the serial capture is `baseline.bin` byte for byte;
- the pair: PASS, `capture gaps: none`, no `capture log:` finding;
- the `capx:` lines removed: PASS (they are neither required nor interpreted);
- a `PROBE sent` record added after READY: FAIL;
- READY moved after the drop: INCONCLUSIVE;
- a different port missing after the drop: INCONCLUSIVE.

The capture patch itself is still under review (Sol R3) and is not installed. If that review changes
the log format, the capture agent regenerates the pair and these cases are rerun.
