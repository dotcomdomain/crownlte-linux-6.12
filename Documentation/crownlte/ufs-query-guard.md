# crownlte UFS query guard

Status: build-only. Nothing in this document has run on the phone.

The read-only diagnostic guard (`CONFIG_SCSI_UFS_CROWNLTE_DIAGNOSTIC_RO=y` plus DT
`crownlte,read-only-diagnostic` on the UFS node, `ufshcd-readonly.h`) used to filter only SCSI
commands, in `ufshcd_queuecommand()`. UFS query requests (and every other device-management UPIU)
bypassed it. Sol review S24 (2026-11-19) found that root userspace on a trial kernel could reach a
persistent write that way: `attributes/max_number_of_rtt` sends WRITE_ATTR bMaxNumOfRTT (0Ch) with no
spec-version check. The inventory of every query write the trial kernel can issue is in
`multimedia-research-2026-11-19.md`, Appendix U (rows U1-U14 below refer to it).

This change adds a query guard with the same gate as the SCSI guard. Where the gate holds, only reads
and four volatile initialization writes reach the device.

## 1. Where it is: one choke point

Every device-management UPIU leaves the host through `ufshcd_issue_dev_cmd()`. It is the only
`ufshcd_send_command()` caller apart from the SCSI path in `ufshcd_queuecommand()`. Its callers are:

- `ufshcd_exec_dev_cmd()`, which carries NOP OUT and every query from `ufshcd_query_flag()`,
  `ufshcd_query_attr()`, `__ufshcd_query_descriptor()` (with their `_retry` wrappers),
  `ufshcd_set_timestamp_attr()` and `ufshcd_read_device_lvl_exception_id()`;
- `ufshcd_issue_devman_upiu_cmd()`, the raw-UPIU path of `ufshcd_exec_raw_upiu_cmd()` (UFS BSG only);
- `ufshcd_advanced_rpmb_req_handler()` (UFS BSG only).

The guard checks each request twice with the pure policy `ufshcd_read_only_devman()` in
`ufshcd-readonly.h`. Both checks read the request fields (transaction code, query function, opcode,
IDN, index, selector), not the caller's intent.

1. **Before the slot is touched** (Fix round 1, S1). Each of the three entry points first runs
   `ufshcd_crownlte_devman_precheck()` on a CPU-only copy of the request:
   - `ufshcd_exec_dev_cmd()` builds the copy with the same function that composes the real header
     (`ufshcd_fill_query_req_upiu()`);
   - the raw-UPIU and RPMB paths check the caller's request buffer.

   The pre-check first requires the reserved slot to be idle (below). Then it refuses with
   **-EPERM**. A refused request therefore never reaches the slot's DMA descriptors (UTRD and UCD).
2. **At the submission boundary.** `ufshcd_issue_dev_cmd()` checks the composed bytes once more
   before `dev_cmd.complete`, the trace point and the doorbell.

**Slot ownership (fail-stop, Fix rounds 4-5, sections 11-12).** On a diagnostic host the kernel
panics (`panic("ufs diag: device-management slot lost")`) as soon as the reserved slot may still be
owned by the controller:
- a request timed out, its clear failed, and its doorbell bit is still set when re-read under
  `outstanding_lock`. If the doorbell has cleared by then, this is a late completion: it is claimed
  and delivered through the normal completion path;
- the slot's outstanding or doorbell bit was found set before composing (an invariant check).

The `ufshcd_hba_stop()` trigger was removed in round 5. **A panic leaves a halted kernel**: the board
resets only if a watchdog is armed at that moment, otherwise the owner force-restarts it (section 12,
S26). There is no latch and no recovery path of our own.

MCQ keeps no such record here, so on a diagnostic host every device-management request fails closed
with -EOPNOTSUPP. ufs-exynos9810 (UFSHCI 2.1) never enables MCQ.

The refusal is logged once per (opcode, idn):

```
ufs diag guard: refused query: function 81 opcode 04 idn 0c index 00 selector 00, not sent (-EPERM, logged once per opcode and idn; 1 refused so far)
```

A non-query transaction (for example an advanced RPMB COMMAND UPIU) is logged once per transaction
code as `ufs diag guard: refused UPIU: transaction 01, ...`. Run sheets can grep `ufs diag guard: refused`.

`ufshcd_issue_devman_upiu_cmd()` ignores the return value of `ufshcd_issue_dev_cmd()` by design. Its
pre-check therefore returns -EPERM to the caller instead of an empty response.

**UFS BSG** stays compiled out (`# CONFIG_SCSI_UFS_BSG is not set`). Since Fix round 1 (S3) it is also
**not registered on a diagnostic host** even if it is enabled later; boot then logs
`ufs diag guard: UFS BSG not registered on a read-only diagnostic host`. UFS BSG also carries two
paths that this guard does not see:
- raw UIC commands, passed straight to the UIC dispatcher;
- raw task-management UPIUs, copied into a UTMR descriptor without a type check.

The kernel's own UIC commands stay unfiltered: link startup, power mode, hibern8 and the host
driver's DME settings, which section 8 covers. So do its own task-management requests (ABORT TASK, LU
RESET from the SCSI error handler). These set volatile link or command state and change no device
configuration. Generic SCSI BSG (`/dev/bsg/*`) goes through `ufshcd_queuecommand()` and the SCSI guard.

The gate is `ufshcd_crownlte_diag()`. Its expression is the one `ufshcd_queuecommand()` used before,
now shared by the SCSI guard, the query guard, the RTC gating and the BSG skip. Every current crownlte DTB has
the property, the daily int14 DTB too (`integration-16.md`, `ufs-write-plan.md`).

## 2. Policy

| Request | Verdict |
|---|---|
| NOP OUT (transaction 00h) | sent |
| QUERY REQUEST (16h), READ DESCRIPTOR / READ ATTRIBUTE / READ FLAG (01h/03h/05h), standard read function (01h), any IDN/index/selector | sent |
| WRITE ATTRIBUTE **bActiveICCLevel** (03h), standard write function (81h), index 0, selector 0 | sent |
| WRITE ATTRIBUTE **wExceptionEventControl** (0Dh), 81h, index 0, selector 0 | sent |
| SET FLAG **fDeviceInit** (01h), 81h, index 0, selector 0 | sent |
| SET FLAG or CLEAR FLAG **fBackgroundOpsEn** (04h), 81h, index 0, selector 0 | sent |
| every WRITE DESCRIPTOR (02h) | **-EPERM** |
| every other WRITE ATTRIBUTE, including bMaxNumOfRTT 0Ch, bRefClkFreq 0Ah, dSecondsPassed 0Fh, bConfigDescrLock 0Bh, bBootLunEn 00h, bOutOfOrderDataEn 04h, qTimestamp 30h, HID and WriteBooster attributes | **-EPERM** |
| every other SET/CLEAR FLAG, including fPermanentWPEn 02h, fPowerOnWPEn 03h, fPurgeEnable 06h, fPhyResourceRemoval 08h, CLEAR fDeviceInit, the WriteBooster flags | **-EPERM** |
| TOGGLE FLAG (08h), query NOP (00h), reserved or vendor opcodes | **-EPERM** |
| a read opcode with the write function, or the reverse; any other query function; an allowlisted write with a non-zero index or selector | **-EPERM** |
| any other transaction code (COMMAND / advanced RPMB, ...) | **-EPERM** |

### Persistence of the allowlisted writes

The JEDEC JESD220C (UFS 2.1) text is not available here; Appendix U marked persistence as [inf] for
the same reason. The source used instead is two UFS 2.1 device data sheets that reproduce the spec's
attribute and flag tables. They agree with each other row by row:

- **ISSI IS27TH064G21/128G21/256G21, "64GB/128GB/256GB Embedded UFS 2.1", Rev A1:** Table 3-1
  Attributes (p. 13-14) and Table 4-1 Flags (p. 14).
- **Kingston UFS32G-TXA7-GA20, "Universal Flash Storage (UFS 2.1)":** its attribute and flag tables.

Text was extracted from the PDFs' content streams. These are vendor copies, not the JEDEC document, so
treat this as strong secondary evidence.

| IDN | Name | Access property (both data sheets) | Verdict |
|---|---|---|---|
| attr 03h | bActiveICCLevel | Read / Volatile | allowed. The kernel comment agrees: "volatile ... as per latest v2.1 spec" (`ufshcd_set_active_icc_lvl()` caller) |
| attr 0Dh | wExceptionEventControl | Read / Volatile (default 0000h) | allowed |
| flag 01h | fDeviceInit | Read / Set only (Kingston: "1b: Device initialization in progress"; the device clears it) | allowed |
| flag 04h | fBackgroundOpsEn | Read / Volatile (default 1) | allowed |
| attr 0Ch | bMaxNumOfRTT | Read / Persistent (default 02h) | refused |
| attr 0Ah | bRefClkFreq | Read / Persistent | refused |
| attr 0Fh | dSecondsPassed | **Write only** (no Volatile/Persistent stated) | refused: its persistence is not established |
| attr 00h | bBootLunEn | Read / Persistent | refused |
| attr 0Bh | bConfigDescrLock | Read / Write once | refused |
| attr 04h | bOutOfOrderDataEn | Read / Write once | refused |
| attr 07h/08h | bMaxDataIn/OutSize | Read / Persistent | refused |
| flag 02h | fPermanentWPEn | Read / Write once | refused |
| flag 03h | fPowerOnWPEn | Read / Power on reset | refused |
| flag 06h | fPurgeEnable | Write only / Volatile | refused (not needed) |
| flag 08h | fPhyResourceRemoval | Read / Persistent | refused |

All four allowlisted writes are also sent by the stock 4.9 kernel on every boot (Appendix U, U1-U5:
`K49/drivers/scsi/ufs/ufshcd.c:4009, 5022, 5071, 4949/4984, 6326`). The device is a Samsung
KLUDG4U1EA-B0C1 (UFS 2.1 [inf], Appendix U). A read-only check on a trial,
`cat /sys/bus/platform/devices/11120000.ufs/device_descriptor/specification_version`, should print
`0x0210`.

## 3. What happens to each refused write that 6.12 can issue

| Write (Appendix U) | Path on a diagnostic host after this change |
|---|---|
| U8 dSecondsPassed | The RTC work is **not scheduled** on a diagnostic host: not after probe (`ufshcd_add_lus()`), not after resume (`__ufshcd_wl_resume()`). The sysfs `rtc_update_ms` store returns -EPERM, so the period stays 0. Nothing else schedules it, so there is no write, no error line and nothing on resume. If it ever ran anyway, the guard refuses the write: one "Failed to update rtc -1" line, and no reschedule because the period is 0. |
| U7 bMaxNumOfRTT, automatic | `ufshcd_set_rtt()` returns before any query below UFS 4.0. On a 4.0+ device the write is refused: "failed writing bMaxNumOfRTT", and init continues (void function). |
| U7 bMaxNumOfRTT, sysfs | The store returns -EPERM to the writer, with queues unfrozen and RPM put as usual. With the second commit (section 5) it returns -EOPNOTSUPP below UFS 4.0, before any query. |
| U6 bRefClkFreq | Unreachable (no `ref_clk` clock or `ref-clk-freq` in the DTBs). If reached: `ufshcd_set_dev_ref_clk()` logs the error, and its result is ignored by `ufshcd_device_init()`, so probe continues. |
| U9 qTimestamp | Below UFS 4.0, `ufshcd_set_timestamp_attr()` returns before any query. On 4.0+: refused, one "failed to set timestamp" line per init or resume, no retry. |
| U10 WriteBooster flags | WB is not allowed on this device. If it were: refused, `ufshcd_wb_toggle()` and friends log and return the error; init continues. |
| U12 HID writes | Sysfs group invisible below UFS 4.1. If visible, the store returns -EPERM. |
| U13 WRITE_DESC, raw UPIU, advanced RPMB | BSG compiled out, and not registered on a diagnostic host if built (Fix round 1 S3). The raw-UPIU and RPMB entry points still refuse with -EPERM before touching the slot. |

On a diagnostic host -EPERM is terminal (Fix round 1 S6):
- the `_retry` wrappers stop at the first -EPERM;
- the query helpers and wrappers print no error line of their own for it;
- the guard line appears once per (opcode, idn), keyed on the full opcode byte.

The only other source of -EPERM there is a device Reject UPIU, which logs its own line in
`ufshcd_dev_cmd_completion()`. A caller's own message stays, for example "bRefClkFreq setting ...
failed" or "failed writing bMaxNumOfRTT". None of the refused writes is on the
init or resume path of a UFS 2.1 device. The allowlisted writes behave exactly as before, so init,
suspend (`ufshcd_disable_auto_bkops()`) and resume (`ufshcd_bkops_ctrl()`, ICC level and fDeviceInit
on a reset-and-restore) are unchanged.

## 4. Boot self-test

`ufshcd_crownlte_query_selftest()` runs once at the end of `ufshcd_async_scan()` after the first
successful probe and LU scan of a diagnostic host. That is late: after PID1 releases the held probe.
Since Fix round 1 (S5) it runs only under three conditions:
- it holds a reference to the device W-LU, taken under `host_lock` as `ufshcd_set_dev_pwr_mode()`
  does;
- it holds a runtime-PM reference on that same device (`pm_runtime_resume_and_get()`), and the
  resume succeeded;
- with `host_sem` held, the host is not shutting down and `ufshcd_state` is OPERATIONAL.

Otherwise it prints `FAIL (not run: ...)`. When the conditions hold:

1. It reads bMaxNumOfRTT and bActiveICCLevel for real. These are allowed queries. It stops at the
   first failed read (Fix round 1 S1).
2. It switches its own task into a dry run and makes four requests through the normal query API:
   - WRITE_ATTR bMaxNumOfRTT with the value just read, through `ufshcd_query_attr()`. Must return -EPERM.
   - TOGGLE_FLAG fBackgroundOpsEn, through `ufshcd_query_flag()`. Must return -EPERM.
   - WRITE_DESC of the Device descriptor (IDN 0, read-only on the device), through
     `__ufshcd_query_descriptor()`. Must return -EPERM.
   - WRITE_ATTR bActiveICCLevel with the value just read, through `ufshcd_query_attr()`. This one is
     allowlisted: it must return -EINPROGRESS ("allowed, stopped by the dry run").
3. It counts this task's calls that are about to ring the doorbell in `ufshcd_issue_dev_cmd()`. The
   count must be 2 after the reads and still 2 at the end. The reads' successful completion is the
   evidence that they were sent.

It prints exactly one line, which the run sheets grep. The attribute values below are examples; -1 is
-EPERM, -115 is -EINPROGRESS, and 1 means "not attempted":

```
ufs diag guard self-test: PASS (dry run: WRITE_ATTR bMaxNumOfRTT=0x2 -1, TOGGLE_FLAG fBackgroundOpsEn -1, WRITE_DESC DEVICE -1, expect -1; allowlisted WRITE_ATTR bActiveICCLevel=0x.. -115, expect -115; reads 0 0; UPIUs sent by the test 2 after the reads, 2 at the end, expect 2 and 2)
```

Every other outcome prints `ufs diag guard self-test: FAIL (...)` at KERN_ERR with the same fields, or
`FAIL (not run: ...)` when the W-LU, its runtime resume or the host state is not usable. If a read
fails, nothing after it is attempted.

**Why the dry run cannot reach the device.**

- **Marker scope.** `hba->crownlte_qst_task` and `crownlte_qst_dry_run` are written only by the
  self-test, for its own task. Every query in 6.12 runs synchronously in the caller's task, so the
  marker `crownlte_qst_task == current` matches the self-test's own requests and no others.
- **Where the dry run stops** (Fix round 1 S1/S2). Every dry-run request goes through
  `ufshcd_crownlte_devman_precheck()` in `ufshcd_exec_dev_cmd()`, on the CPU-only copy, before
  `ufshcd_compose_dev_cmd()` writes anything to the reserved slot. In order:
  1. the slot must be idle;
  2. the **production refusal**, the same branch every caller gets, returns -EPERM;
  3. the dry-run stop returns -EINPROGRESS whatever the verdict.

  So a dry-run request never writes the slot's DMA descriptors and never reaches the doorbell.
  `ufshcd_issue_dev_cmd()` also stops dry-run requests unconditionally after its own production
  check, before the doorbell, as a backstop.
  - If the production refusal is broken or removed, a refused request comes back -EINPROGRESS. The
    self-test reports FAIL, and still nothing has been composed or sent.
  - The positive control (bActiveICCLevel) shows that the stop does not depend on a refusal.
- **What it shares with a real write.** It uses the same API functions, `ufshcd_dev_man_lock()`, the
  same header-filling function and the same pre-check, refusal branch and policy function. It does
  not compose into the slot.
- **Counting.** `crownlte_qst_sent` is incremented for the marked task right before
  `ufshcd_send_command()`, after the dry-run stop. It counts calls about to ring the doorbell: 2 after
  the reads, and it must not move during the dry run (2 at the end).
- **Second line of defence.** Each request is harmless if it were sent: the two attribute writes
  repeat the values just read, toggling fBackgroundOpsEn is volatile, and the Device descriptor is
  not writable. No persistent flag such as fPermanentWPEn is used in the test.
- **Logging.** Dry-run refusals do not consume the log-once bits and suppress the query functions'
  own error lines. A later real refusal is therefore still logged, and the self-test adds only its
  one line.

## 5. Daily kernel (no diagnostic property): decision

Without `crownlte,read-only-diagnostic` the guard, the RTC gating and the self-test are all off, and
query behaviour is exactly upstream 6.12. Today every crownlte DTB, the daily one included, still has
the property. This decision matters for the later write-enabled kernel (`ufs-write-plan.md`).

**Decision: gate the sysfs `max_number_of_rtt` store at UFS 4.0** (separate commit). Below
`wspecversion 0x400` the store returns -EOPNOTSUPP before any query; reading the attribute stays
allowed. Reasons:

- Upstream already gates the automatic writer at 4.0 ("RTT override makes sense only for UFS-4.0 and
  above", `ufshcd_set_rtt()`).
- bMaxNumOfRTT is Read / Persistent on UFS 2.1 (section 2).
- The stock 4.9 kernel never writes it.
- On a UFS 2.1 device, a root write could only change a persistent device setting that nothing in the
  system manages.

On a diagnostic host the store is refused either way: by this gate first, by the query guard on 4.0+.

Further proposal for `ufs-write-plan.md` 2.3, not implemented here: keep this query policy in the
write-enabled daily kernel too. It already forbids WRITE_DESC and the persistent flags forever, and
needs nothing beyond the four volatile writes.

## 6. Tests and build

- **Host test** `tools/testing/crownlte/ufs-query-guard-test.sh`:
  - It compares `ufshcd_read_only_devman()` with an independent oracle over every query function x
    opcode x IDN, with index and selector in {0, 1, 80h, FFh}, and over every transaction code.
    Result: PASS, 268,501,009 checks, exactly 5 allowed writes (the table above), 12,288 allowed
    reads.
  - It also builds five mutants of the policy, and all five must FAIL. They allow bMaxNumOfRTT, drop
    the write-function check, allow CLEAR fPermanentWPEn, allow COMMAND UPIUs, and allow reads with
    any function. Result: 5/5 killed.
  - Since Fix round 1 (S7):
    - the script fails unless the baseline binary itself exits 0 with its PASS summary;
    - a mutant counts as killed only on exit 1 with the FAIL summary;
    - a sanitizer abort (ASan exit 97, UBSan exit 98) or any other status is reported as a broken
      run, not a kill.
  - **Limit:** the oracle is written separately but repeats the policy's literals (IDNs, opcodes,
    functions). It catches coding slips, not a wrong reading of the UFS spec (section 2 covers that),
    and it does not test the kernel's submission path (sections 1 and 4).
- **Existing test.** `ufs-ro-guard-test.sh` (SCSI policy) is unchanged and still passes.
- **Build:** `make O=/mnt/ssd/ufsq-out ARCH=arm64 LLVM=-18` with the int16 config (sha256
  `31502178...`, olddefconfig identical):
  - rc 0. The 73 warnings are all the known vendor bcmdhd ones, and none is from the change.
  - W=1 on `ufshcd.o` and `ufs-sysfs.o` gives 0 warnings.
  - A re-make compiles nothing.
  - Image with both commits applied, sha256 `a2a550092cf5443f34a0c98f1fe23c13ad08c60fc4abfc55a954cb7390e8ab1b`
    (33,677,320 bytes). Superseded by Fix round 1 (section 8).
- **Self-test on hardware:** not run. The first trial with this Image should check, in this order:
  1. `ufs diag guard self-test: PASS`;
  2. no `ufs diag guard: refused` line on a UFS 2.1 boot, suspend and resume, because no refused write
     is on those paths (section 3);
  3. no `Failed to update rtc` line.

## 7. Re-check when

- The device changes. Check `specification_version`: from 0x0400 the automatic RTT and qTimestamp
  writers run and are refused with an error line each, and the sysfs RTT store reaches the guard.
- A new 6.12 caller needs a write. It must be added to `ufshcd_read_only_devman()` with persistence
  evidence, and to the host test's oracle.
- `CONFIG_SCSI_UFS_BSG` is turned on. It is not registered on a diagnostic host; on a daily kernel
  without the property it is a new userspace path.

## 8. Fix round 1 (Sol 6.2 R1 on `52cf5131c` + `aaba3dc4c`)

Each finding was checked against the code before the fix.

| # | Finding (verified) | Fix |
|---|---|---|
| S1 (blocker) | **Confirmed.** On a timed-out request whose clear fails, `ufshcd_wait_for_dev_cmd()` returns -ETIMEDOUT with the slot still in `outstanding_reqs` (SDB) or not tracked (MCQ). The next composition, whether a dry-run write or a normally refused query, rewrote the same UTRD and UCD before any check, so a late controller fetch could see it. | (1) **CPU-only check first.** On a diagnostic host every entry point (`ufshcd_exec_dev_cmd()`, raw UPIU, RPMB) runs `ufshcd_crownlte_devman_precheck()` on a CPU-only copy before the slot is touched. `ufshcd_exec_dev_cmd()` builds the copy with `ufshcd_fill_query_req_upiu()`, the function that also fills the real header. A refused or dry-run request never writes the slot. (2) **No reuse of an uncleared slot.** The pre-check returns -EBUSY while the slot's `outstanding_reqs` bit or doorbell bit is set, until the completion path or a host reset releases it. MCQ fails closed. (3) **Self-test** stops at the first failed read. |
| S2 (blocker) | **Confirmed.** The dry run returned before the production branch, so deleting the production `return err` would leave the self-test passing. | The dry run now goes through the production refusal (the pre-check's guard branch, the same one every caller gets) and is then stopped unconditionally, whatever the verdict, before composition. `ufshcd_issue_dev_cmd()` keeps the order production check, then unconditional dry-run stop, then counter, then doorbell. If the production refusal is removed, a refused request comes back -EINPROGRESS and the test FAILs. The counter is described as "calls about to ring the doorbell"; the reads' successful completion is the evidence they were sent. |
| S3 (should) | **Confirmed in code** (`ufs_bsg.c`: UIC to `ufshcd_send_bsg_uic_cmd()`; TASK_REQ copied into `treq` without a type check). Not reachable: `CONFIG_SCSI_UFS_BSG=n`, and generic SCSI BSG goes through `ufshcd_queuecommand()`. | Ruling: `ufshcd_add_lus()` does not call `ufs_bsg_probe()` on a diagnostic host, even if UFS BSG is enabled later. Boot logs `ufs diag guard: UFS BSG not registered on a read-only diagnostic host` in that case. `ufs_bsg_remove()` already returns without a node. A comment there explains why the kernel's own UIC and task-management paths stay unfiltered (section 1). |
| S4 (should) | **Confirmed:** the POWERDOWN exception did not check the target LU or the request type. | Ruling: **keep** the exception. Stock 4.9 sends SSU POWERDOWN on every suspend and the sleep trial needs it. In diagnostic mode no host data is written; a device-internal cache flush on POWERDOWN is device housekeeping, outside the host-issued-write guarantee (Appendix U). Tightened to match exactly how `ufshcd_set_dev_pwr_mode()` / `ufshcd_execute_start_stop()` build it: `cmd->device == hba->ufs_device_wlun` and `RQF_PM` set on the request (`BLK_MQ_REQ_PM` becomes `RQF_PM` in `block/blk-mq.c`). The existing conditions are unchanged: system sleep, `pm_op_in_progress`, the exact CDB, no data. |
| S5 (should) | **Confirmed:** the access check only tested `shutting_down`, and the result of `ufshcd_rpm_get_sync()` was ignored. | The self-test takes a W-LU reference under `host_lock` (as `ufshcd_set_dev_pwr_mode()` does), calls `pm_runtime_resume_and_get()` on that same device, and requires the resume to succeed and `ufshcd_state` OPERATIONAL before any read. It drops the PM reference and the device reference on the same device. |
| S6 (should) | **Confirmed:** the `_retry` wrappers retried refusals three times and the helpers logged each one. The log key merged opcodes from 0Eh up. | On a diagnostic host -EPERM is terminal in all three `_retry` wrappers. `ufshcd_crownlte_quiet_err()` suppresses the helper and wrapper error lines for -EPERM and for dry-run requests. The log bitmaps are keyed on the full opcode byte x IDN (64 Ki bits), plus one bit per transaction code for non-query UPIUs. |
| S7 (should) | **Confirmed:** `"$t/t" \| tail` reported tail's status, and any nonzero mutant exit counted as a kill. | The script captures the baseline output and requires exit 0 plus the PASS summary. A mutant is killed only on exit 1 plus the FAIL summary. ASan and UBSan exit 97 and 98, reported as "broken run". Checked both ways: a broken baseline header makes the script exit 1 ("baseline FAILED"), and a mutant that crashes (UBSan, exit 98) is reported as a broken run, so the script exits 1. The oracle's limit is stated in the test and in section 6. |
| S8 (nit) | **Confirmed.** | `Documentation/ABI/testing/sysfs-driver-ufs`: writing `max_number_of_rtt` is supported from UFS 4.0 (wSpecVersion >= 0x0400); earlier devices return -EOPNOTSUPP and the attribute is unchanged. |

**Out of scope by ruling: UniPro peer attribute writes.** These are link-layer settings sent as
DME_PEER_SET over UIC, not query UPIUs:
- the calibration's PA_TActivate peer write, `ufs-cal-9810.c:568`, via `ufs_lld_dme_peer_set()`;
- the core's Samsung quirk tuning, `ufshcd_quirk_tune_host_pa_tactivate()` (PA_TACTIVATE peer set);
- TX_LCC disable, `ufshcd_disable_tx_lcc()` (peer).

All of them use `ATTR_SET_NOR`. No caller in `drivers/ufs` uses the STATIC variants
(`ufshcd_dme_st_set()`, `ufshcd_dme_peer_st_set()`). These values are reset at link startup and power
cycle, so they are recorded as volatile link configuration and not filtered.

**Fix round 1 build and tests.**
- **Build:** `make O=/mnt/ssd/ufsq-out ARCH=arm64 LLVM=-18`, int16 config unchanged:
  - rc 0, no new warnings;
  - W=1 on `ufshcd.o` gives 0 warnings;
  - a re-make compiles nothing.
- **Image** sha256 `8967a71ce73493a3722aa50eff99f41c35af6e4eec3e4f4ff5f6ed928b72600b` (33,677,320 bytes). It replaces `a2a55009...` for the first trial
  (section 6).
- **Host tests:** `ufs-query-guard-test.sh` PASS (268,501,009 checks, 5 allowed writes, 5/5 mutants
  killed); `ufs-ro-guard-test.sh` PASS.
- **Not covered by a test:** the slot-ownership refusal and the S4/S5 conditions are kernel paths with
  no host model. They were checked by reading the code only.

## 9. Fix round 2 (Sol 6.2 R2 on `7684640f9` + `489262a43`)

**Superseded by Fix round 3 (section 10).** The fence, its release paths, the counted completions,
the reset drain and the suspend refusal described here were removed. This section is kept as the
record of what R2 found.

The R2 review was cut off by the reviewer platform's content filter. That is not a finding. Before it
stopped, it reported that both host test suites passed and named two timeout cases in the round-1
slot-busy logic. Both were verified in the code before fixing.

### T1: wedge (confirmed)

When `ufshcd_clear_cmd()` fails, the SDB timeout branch of `ufshcd_wait_for_dev_cmd()` logs "failed to
clear tag" and returns -ETIMEDOUT. The slot's bit stays in `outstanding_reqs` and nothing schedules
recovery: upstream has no error-handler trigger for an uncleared device-management request. The
round-1 pre-check then refused every later request with -EBUSY, permanently.

**Fix.**
- **Fence and schedule recovery.** The locked section that sees the bit still pending (and sets
  `dev_cmd.complete = NULL`) now also sets the fence: `crownlte_slot_fenced`, with
  `crownlte_fence_gen` set to the generation of that request. After unlocking it calls
  `ufshcd_force_error_recovery()`, the upstream helper that sets `force_reset` and schedules the
  error handler (state `EH_SCHEDULED_FATAL`). The error handler then runs
  `ufshcd_reset_and_restore()`. Log line: `ufs diag guard: device-management slot N fenced (request
  timed out and could not be cleared); forced host reset scheduled`.
- **Release by the host reset.** `ufshcd_host_reset_and_restore()` runs `ufshcd_hba_stop()` (doorbell
  cleared), then `ufshcd_complete_requests(force)`. Release (b) then waits until no completion of the
  fenced slot is running, and releases the fence if the slot's bit and doorbell are clear. Only after
  that come `ufshcd_hba_enable()` and `ufshcd_probe_hba()`, which send the recovery traffic: link
  startup, NOP OUT, fDeviceInit, and the device-parameter and power-mode queries. That is the
  required order: reset clears the doorbell and state, then the fence is released, then recovery
  queries. Every reset path goes through `ufshcd_host_reset_and_restore()`: the error handler,
  `ufshcd_link_recovery()` (error handler during a PM operation), and resume with the link off.
- **Recovery's own timeouts.** If a recovery query itself times out uncleared, it fences again and
  re-queues the error handler. `ufshcd_reset_and_restore()` also retries while the state is not
  OPERATIONAL (the forced schedule sets `EH_SCHEDULED_FATAL`), and the next host reset releases the
  fence. If every retry fails, the host goes to `UFSHCD_STATE_ERROR` as upstream does. The fence then
  stays, and requests fail at once with -EBUSY: no hang.
- **Anomaly.** If the pre-check ever finds the slot's bit or doorbell set without a fence, it fences
  and schedules recovery itself. This should not happen. It keeps the invariant: busy means recovery
  is scheduled.
- **Wait timeout.** If release (b) finds the slot still owned after the stop, or a counted
  completion does not finish within about 20 ms, the fence is kept (`fence kept`) and that reset's
  recovery fails closed.

### T2: early release (confirmed)

`ufshcd_poll()` clears the slot's bit under `outstanding_lock`, then calls `ufshcd_compl_one_cqe()`
outside the lock. That function reads `hba->dev_cmd.complete`. The round-1 check looked only at the bit
and the doorbell, so a new request could pass it, set `dev_cmd.complete`, and then be woken by the old
request's completion.

**Fix.** The fence, not the bit, is what the pre-check honours (it checks both).
- **Claim.** In the locked section where `ufshcd_poll()` (or the LU-reset handler) claims the slot's
  bit, a claim made *while the slot is fenced* is counted (`crownlte_slot_completing++`) and the
  generation is snapshotted.
- **Release (a).** Only after `__ufshcd_transfer_req_compl()`, and so `ufshcd_compl_one_cqe()`, has
  returned, it takes `outstanding_lock` again, uncounts, and releases the fence if the snapshot
  equals `crownlte_fence_gen`.

While fenced, nothing is submitted, so `dev_cmd.complete` stays NULL and the old completion wakes
nobody.

**Two more cases found while modelling (fixed).**
- **Stale release.** A normal completion could stall after waking its waiter, and later clear a fence
  that a newer request had set. Fixed: only a claim made while the fence was already set can release
  it. A fence is only set while the request's bit is pending, and the claim clears that bit under
  the same lock. The generation compare stays as a second check.
- **Concurrent completer during the reset.** The error handler's forced completion can find the slot
  already claimed by a concurrent completer that is still inside `ufshcd_compl_one_cqe()`. On SDB
  this is the interrupt, or blk-mq polling: the host registers a poll queue,
  `nr_maps = HCTX_TYPE_POLL + 1`, `.mq_poll = ufshcd_poll`. Release (b) would then see the bit and
  doorbell clear and release early. Fixed: release (b) waits until `crownlte_slot_completing` is 0.
  A first version used `synchronize_irq()`, which does not cover polling; the model found the race.

### Lock and ordering rules

All fence state is under `hba->outstanding_lock`, the spinlock that already guards
`outstanding_reqs`.

| Step | Where | Under `outstanding_lock` |
|---|---|---|
| submit | `ufshcd_issue_dev_cmd()`, before `ufshcd_send_command()` | `crownlte_slot_gen++` (diagnostic hosts) |
| fence | `ufshcd_wait_for_dev_cmd()`, clear failed, bit still pending | `dev_cmd.complete = NULL`, fenced, `fence_gen = slot_gen`; the forced reset is scheduled after unlocking |
| check | `ufshcd_crownlte_slot_idle()` (pre-check) | refuse while fenced, or while the slot's bit or doorbell bit is set |
| claim | `ufshcd_poll()`, LU-reset handler | clear the bit; if fenced: `completing++`, snapshot gen |
| release (a) | after `ufshcd_compl_one_cqe()` returned | `completing--`; unfence if the claim was fenced, the slot was cleared, and gen matches |
| release (b) | `ufshcd_host_reset_and_restore()`, after stop and forced completion, before enable/probe | wait for `completing == 0`, then unfence if bit and doorbell are clear |

Process context only for the fence and the check (`dev_cmd.lock` held). The claim and release (a)
also run from the interrupt.

### Suspend, resume and shutdown with a fenced slot

- **System or runtime suspend.** `__ufshcd_wl_suspend()` returns -EBUSY at once while fenced, and
  forces recovery unless the error handler is already running. This is the same pattern upstream
  uses when the device or link is not active. `ufshcd_wl_suspend()` releases `host_sem` on failure,
  so the queued error handler can run. No PM operation waits on the fence.
- **Resume.** With the link off (spm_lvl 5 on this device), `__ufshcd_wl_resume()` resets the host
  (`ufshcd_reset_and_restore()`), and release (b) frees the slot before the restore queries. With the
  link active, its device-management requests fail fast with -EBUSY: `ufshcd_bkops_ctrl()`'s result
  is ignored there. The queued error handler runs once resume releases `host_sem`. Runtime PM is
  effectively off on this host (no `UFSHCD_CAP_RPM_AUTOSUSPEND`).
- **Shutdown.** It goes on. Its device-management requests fail fast; nothing waits on the fence.
- **Self-test.** It holds `host_sem`, so the error handler waits for it. It stops at the first failed
  read and releases `host_sem`.

### Host model: `tools/testing/crownlte/ufs-slot-fence-model.py`

A breadth-first search over every interleaving of these actors:
- the submitter: pre-check, submit, timeout with the clear succeeding or failing;
- the controller: completes at any time, or never;
- a concurrent completer: claim, `ufshcd_compl_one_cqe()`, release (a);
- the error handler: start, stop, forced completion, release (b), recovery query.

Bounds: 3 user submissions, 4 error-handler runs.

It checks four properties:
- **I1, no early release.** A request is composed only while the doorbell and bit are clear and no
  completion of the old request is between claim and the end of `ufshcd_compl_one_cqe()`.
- **I2.** A waiter is woken only by its own request's completion.
- **I3.** Recovery is never refused by a fence from before the reset.
- **L, no wedge.** From every fenced state, an unfenced state is reachable without the controller
  ever completing. A pending error-handler run beyond the model's bound counts as live.

Result: **PASS**, 3,260 states, 0 violations, 0 wedged states. All 7 mutants are caught:
- the round-1 logic: wedge and I1, which reproduces T1 and T2;
- no error-handler scheduling: wedge;
- release by any claim: I1;
- release at claim time: I1;
- a pre-check that ignores the fence: I1;
- release (b) without the bit and doorbell check: I3;
- release (b) without waiting for a counted completion: I1.

The generation compare alone is redundant given the fenced-at-claim rule; a mutant without it is
equivalent, as the model's docstring states.

**Limits.**
- The model is an abstraction of the code paths listed. It does not model OCS or response contents,
  MCQ (fail-closed), a failing `ufshcd_hba_stop()` (fence kept, argued above), or the LU-reset
  handler's restore of an uncleared bit (counted, not released, by inspection).
- It is a model, not the kernel: nothing here has run on the phone.

### Build and tests (Fix round 2)

- **Build:** `make O=/mnt/ssd/ufsq-out ARCH=arm64 LLVM=-18`, int16 config unchanged:
  - rc 0, 0 warnings;
  - W=1 on `ufshcd.o` gives 0 warnings;
  - a re-make compiles nothing.
- **Image** sha256 `1193ae9eb6c626a36889d427c67bd070c9970605624772efb91b9386a0e7a4a8` (33,677,320 bytes). It replaces `8967a71c...` for the first trial.
- **Host tests:**
  - `ufs-query-guard-test.sh` PASS (268,501,009 checks, 5 allowed writes, 5/5 mutants caught);
  - `ufs-ro-guard-test.sh` PASS;
  - `ufs-slot-fence-model.py` PASS (7/7 mutants caught).

## 10. Fix round 3: fail-closed latch (Sol 6.2 R2b on `00a7931f4`)

**Superseded by Fix round 4 (section 11).** The latch and its -EIO refusals were replaced by
fail-stop. The ruling that drops slot release stands. This section is kept as the record of R2b.

R2b confirmed that the normal SDB completion path fenced and released correctly, for the interrupt
and for blk-mq polling. It also confirmed:
- no sleep under `outstanding_lock` and no lock inversion;
- the dry run exits before composition;
- the self-test prerequisites hold;
- -EPERM is terminal.

But the **release** machinery had blockers in reset, PM and probe (S9-S15).

**Ruling: no slot release in diagnostic mode.** On a RAM-only trial, an uncleared device-management
request is already a fatal fault. The trial result is INCONCLUSIVE whatever happens next, and the
phone comes back through the PID1 deadline restart. Losing UFS for the rest of the trial is
acceptable; a hang or a second reset is not.

### Design

- **Latch** `hba->crownlte_devcmd_dead`, diagnostic hosts only. It is set under `outstanding_lock`
  at most once and never cleared: not by a completion, a reset or a resume. The first set logs
  `ufs diag: device-management slot lost, failing closed (<reason>)`. It is set when:
  - a request timed out, `ufshcd_clear_cmd()` failed and the bit is still pending. This is the same
    locked section in `ufshcd_wait_for_dev_cmd()` that forgets the waiter;
  - `ufshcd_hba_stop()` failed (S9): HCE did not clear, so nothing proves that the controller stopped
    fetching the slot;
  - after a successful `ufshcd_hba_stop()`, the slot's doorbell bit is still set. Every reset path
    goes through `ufshcd_hba_stop()`;
  - `ufshcd_crownlte_slot_idle()` (the pre-check) finds the slot's outstanding or doorbell bit set.
- **After the latch**, every device-management entry point returns **-EIO** at once. That covers
  `ufshcd_exec_dev_cmd()` (queries and NOP OUT, from any caller: probe, the error handler, link
  recovery, PM, sysfs, the self-test), the raw-UPIU path and the RPMB handler. The pre-check
  returns before the slot's descriptors are touched, and nothing waits.
  `ufshcd_issue_dev_cmd()` also returns -EIO before the doorbell if the latch was set after the
  pre-check, for example by a failed stop in the error handler.
- **Retries and logging.** The `_retry` wrappers treat -EIO under the latch as terminal (no retry),
  and the query helpers print no error line for it.
- **No custom recovery ownership.** The latch schedules no error handler and adds no wait.
  Upstream error handling and PM run their normal code: their device-management requests fail
  fast, so link recovery or probe fails and the host reaches `UFSHCD_STATE_ERROR` the upstream way.
  The diff against `e98ad47f0` adds no `ufshcd_force_error_recovery()` or `ufshcd_schedule_eh_work()`
  call; the four that remain are upstream's.
- **SCSI is unaffected.** SCSI commands use other slots and still pass the read-only SCSI guard.
- **Removed from rounds 1-2:** the fence and both releases (completion, reset), the generation and
  completion counters, the reset drain loop, and the suspend -EBUSY special case.
- **Kept:** the CPU-only pre-check before composing, the dry-run stop, the allowlist, the self-test
  and -EPERM as terminal.

### Every path terminates with device-management requests returning -EIO

Checked in the code; all bounds are upstream constants.

| Path | Behaviour after the latch |
|---|---|
| `ufshcd_verify_dev_init()` (probe and every reset) | NOP OUT loop, at most `NOP_OUT_RETRIES` (10) attempts, each -EIO at once, then the probe fails |
| `ufshcd_probe_hba()` / initial async scan (S13) | the probe fails and sets `UFSHCD_STATE_ERROR`; `ufshcd_async_scan()` skips LU add and self-test and returns. No recovery owner is needed |
| `ufshcd_reset_and_restore()` | at most `MAX_HOST_RESET_RETRIES` (5) host resets, then `UFSHCD_STATE_ERROR`; link startup is UIC (not latched), at most `DME_LINKSTARTUP_RETRIES` |
| `ufshcd_err_handler()` | at most `MAX_ERR_HANDLER_RETRIES` (5) rounds, then `UFSHCD_STATE_ERROR` |
| `ufshcd_link_recovery()` (error handler during a PM operation, S12) | single `ufshcd_host_reset_and_restore()`, which fails, then ERROR. Round 3 starts no error handler, so it adds no concurrent recovery |
| system suspend | `__ufshcd_wl_suspend()` ignores device-management results on the system path (`ufshcd_disable_auto_bkops()`); SSU is SCSI. No new failure path |
| resume | link off: `ufshcd_reset_and_restore()` fails (bounded) and resume returns the error. Link active: `ufshcd_bkops_ctrl()`'s result is ignored |
| shutdown | its device-management requests fail fast; no wait |
| exception-event work (`eeh_work`), sysfs/debugfs, hwmon | fail fast with -EIO |

### Mapping S9-S16

| # | Finding | Round 3 |
|---|---|---|
| S9 | Release after a failed `ufshcd_hba_stop()` (void, it only logs the HCE timeout) with no proof that DMA stopped | No release exists. A failed stop, or a slot doorbell bit still set after a stop, sets the latch |
| S10 | The drain timeout kept the fence, but the caller re-enabled and probed anyway; NOP OUT got -EBUSY, and single-attempt link recovery marked ERROR | Drain removed. After the latch, probe's NOP OUT gets -EIO at once and the host reaches ERROR the upstream way, which the ruling accepts |
| S11 | System suspend could deadlock: suspend holds `host_sem`, then `flush_work(eh_work)`, while the error-handler worker waits for `host_sem` | The suspend special case and all forced recovery from this code are removed; the latch schedules no error handler. The only `flush_work(&hba->eh_work)` is in `ufshcd_eh_host_reset_handler()`, which upstream already avoids during a PM operation (link recovery instead) |
| S12 | The error handler's `pm_op_in_progress` shortcut started a second `ufshcd_link_recovery()` alongside resume's reset, bypassing `shutting_down` | Not triggered by this code any more; upstream behaviour is unchanged |
| S13 | A fence before the W-LU exists left no recovery owner | No owner needed: the probe fails and sets ERROR (table above) |
| S14 | The suspend -EBUSY path left `system_suspending` set | Path removed. Upstream clears `system_suspending` only in `ufshcd_wl_resume()`, but the latch adds no system-suspend failure path (table above), so nothing else changed |
| S15 | The model left out these interleavings | Replaced by `ufs-devcmd-latch-model.py` (below): stop failure, forced completion, bounded probe retries, the error handler starting at any point |
| S16 | The RTT sysfs gate applies in all modes | Kept, deliberately (section 5). `Documentation/ABI/testing/sysfs-driver-ufs` now says it is deliberate in every mode. It returns -EOPNOTSUPP before parsing on pre-4.0 devices; parsing first is not needed for correctness |

### Host model: `tools/testing/crownlte/ufs-devcmd-latch-model.py`

It replaces `ufs-slot-fence-model.py`. A breadth-first search over these actors:
- the user submitter: pre-check, submit, timeout with the clear succeeding or failing;
- the controller: completes, or never; not quiesced after a failed stop;
- a completer: claim, then `ufshcd_compl_one_cqe()`;
- one error-handler run, starting at any point: up to 2 host resets. Each reset is a stop
  (succeeding or failing), a forced completion, then up to 2 NOP OUT attempts through the same
  pre-check; failure ends in ERROR.

It checks:
- **P1.** The latch is set at most once and never cleared.
- **P2.** No request is composed after the latch.
- **P3.** Nothing is composed while the controller may own the slot: bit or doorbell set,
  controller not quiesced, or an old completion still in progress.
- **P4.** A waiter is woken only by its own completion.
- **T.** Every path terminates: no cycle, no stuck state, and a finite state space.

Result: **PASS**, 718 states. All 5 mutants are caught:
- release after the latch: P1;
- slot touched after the latch: P2;
- no latch on a failed clear: P3;
- no latch on a failed stop: P3;
- an error handler whose reset retries never run out: T, unbounded growth. This shows the
  termination check is not vacuous.

### Build and tests (Fix round 3)

- **Build:** `make O=/mnt/ssd/ufsq-out ARCH=arm64 LLVM=-18`, int16 config unchanged:
  - rc 0, 0 warnings;
  - W=1 on `ufshcd.o` gives 0 warnings;
  - a re-make compiles nothing.
- **Image** sha256 `427fe56153e85995e9c2bfdc7eb86edd5486289e178cf9cdb1a399d865682b13` (33,677,320 bytes). It replaces `1193ae9e...` for the first trial.
- **Host tests:**
  - `ufs-query-guard-test.sh` PASS (268,501,009 checks, 5 allowed writes, 5/5 mutants caught);
  - `ufs-ro-guard-test.sh` PASS;
  - `ufs-devcmd-latch-model.py` PASS (5/5 mutants caught).
- **What the first trial should look for:**
  - the self-test PASS line;
  - no `ufs diag: device-management slot lost` line;
  - no `ufs diag guard: refused` line on boot, suspend and resume.

## 11. Fix round 4: fail-stop (Sol 6.2 R3 on `e7a57ced0`)

R3 confirmed:
- with the property absent, behaviour is identical to upstream apart from the deliberate RTT gate;
- the allowlist, the CPU-memory check with the shared encoder, the dry-run stops and the self-test
  prerequisites;
- no sleep under `outstanding_lock`;
- all host tests pass.

It raised S17-S24.

### Scope

The guard's job is **no host-issued persistent UFS write in diagnostic mode**. Liveness of
*upstream* error recovery after the UFS link has already failed is out of scope (ruling), unless our
code adds the path. R3's evidence for those paths is recorded here and not patched:
- **S19:** a latched request could spin in `ufshcd_hold()`'s clock-ungate loop when hibern8 exit
  fails, and `host_sem` held by sysfs or the self-test blocks the error handler.
- **S20:** a PM resume reset and the error handler's `pm_op_in_progress` shortcut
  (`ufshcd_link_recovery()`) can reset concurrently.
- **S21:** a system-suspend SSU timeout can keep re-arming its timer, and a failed suspend leaves
  `system_suspending` set (cleared only in `ufshcd_wl_resume()`).

In that state only allowlisted volatile commands are sent; the read-only SCSI guard and the query
guard are unaffected. The trial is bounded by the PID1 deadline restart and the watchdog.

### Design

On a diagnostic host, if the reserved device-management slot may still be owned by the controller,
`ufshcd_crownlte_slot_lost()` logs one `dev_emerg` line with the reason, then calls
`panic("ufs diag: device-management slot lost")`.

**Timed-out request whose clear failed** (`ufshcd_wait_for_dev_cmd()`, SDB):
- **Bit already claimed** by a completer: wait again for the delivery, as upstream does.
- **Bit pending:** the slot's doorbell bit is **re-read under the same `outstanding_lock`** (S18).
  - *Still set:* `dev_cmd.complete = NULL`, "failed to clear tag", panic.
  - *Cleared:* the controller finished after the clear's last poll and no completer has claimed it
    yet. This is a **late completion**. It is claimed here exactly as `ufshcd_poll()` claims (clear
    the bit under the lock; the completers only take bits whose doorbell is clear and whose bit is
    set, so they cannot claim it again).
  - *As of round 5 (S28):* `dev_cmd.complete` stays published on this branch.
    `ufshcd_compl_one_cqe()` runs outside the lock, and the waiter consumes the completion through
    the regular wait path. One warning line; it never panics.
- **Who holds `dev_cmd.lock`.** The waiter holds it across the wait, so nothing else can be composed
  before the panic. Every path into `ufshcd_issue_dev_cmd()` takes it:
  - `ufshcd_query_flag()`, `ufshcd_query_attr()`, `__ufshcd_query_descriptor()`,
    `ufshcd_verify_dev_init()`, `ufshcd_set_timestamp_attr()`, the raw-UPIU path and RPMB use
    `ufshcd_dev_man_lock()`;
  - `ufshcd_read_device_lvl_exception_id()` uses `mutex_lock()`;
  - `ufshcd_exec_dev_cmd()` and `ufshcd_issue_devman_upiu_cmd()` assert it.

**Other triggers.**
- **`ufshcd_hba_stop()`** failing (HCE did not clear) while the slot's doorbell bit is set: panic.
  **Removed in Fix round 5 (section 12, S25).**
- **Pre-check invariant.** `ufshcd_crownlte_slot_idle()` panics if it finds the slot's outstanding
  or doorbell bit set before composing. Fail-stop never leaves either set, so this is an invariant
  check.

**`panic=30`.** Confirmed in the trial DTB with `fdtq.py`: int16-sleepu `09d59e45` `/chosen/bootargs`
= `panic=30 ro sched_verbose no_console_suspend firmware_class.path=/vendor/firmware`. The int14 DTB
on the build host (`50db2a14`) also carries `panic=30`. **Corrected in Fix round 5 (S26):**
`panic=30` does **not** guarantee a board reset, and a panic can end in a halted kernel (section 12).
**Note:** every current crownlte DTB has `crownlte,read-only-diagnostic`, the 6.12 daily one included,
so the same fail-stop applies there.

**What else changed.**
- **Removed:** the latch (`crownlte_devcmd_dead`) and all its checks, -EIO as a terminal error, and
  the latch-on-stop-success case. Nothing remaining depends on a latch, and no error-handler
  scheduling is added against `e98ad47f0`.
- **RPMB (S23):** `ufshcd_advanced_rpmb_req_handler()` returns -EPERM at entry on a diagnostic host,
  before looking at the supplied UPIU, before any lock and before the slot.
- **Raw UPIU (S23):** `ufshcd_issue_devman_upiu_cmd()` runs the submission check
  (`ufshcd_crownlte_submit_check()`, the same guard and dry-run stop that `ufshcd_issue_dev_cmd()`
  runs) and returns its error before any response is copied. That function's own result stays
  ignored by design.

### Mapping S17-S24

| # | Finding | Round 4 |
|---|---|---|
| S17 | The latch was not serialized with composition and the doorbell: `slot_idle` dropped `outstanding_lock` before composing, `hba_stop` could latch between `READ_ONCE` and `send_command`, and `hba_stop` does not take `dev_cmd.lock` | No latch. A lost slot panics in the waiter while it holds `dev_cmd.lock`, or in `ufshcd_hba_stop()` immediately; no later composition exists to race with |
| S18 | A late normal completion could trip the latch: the clear's last poll saw the doorbell set, the controller cleared it before the waiter took `outstanding_lock`, and the stale software bit latched | Doorbell re-read under `outstanding_lock`; cleared means claim and deliver normally, never panic (model P2) |
| S19 | Latched requests could spin in the `ufshcd_hold()` ungate loop before checking the latch | Out of scope (upstream liveness after link failure), recorded above; no latch exists any more |
| S20 | The PM resume reset and the error handler's link recovery can reset concurrently | Out of scope (upstream), recorded; our code schedules no error handler |
| S21 | System-suspend SSU timeout timer; failed suspend leaves `system_suspending` set | Out of scope (upstream), recorded, not fixed here |
| S22 | Probe could report success after a mid-probe latch; the fDeviceInit poll ran to its deadline; a BKOPS-disable failure skipped link-off | Gone with the latch: a lost slot panics on the spot. Ordinary device errors behave as upstream |
| S23 | The raw-UPIU helper ignored a terminal error and read the response; RPMB decided on the supplied UPIU header | RPMB refused at entry (-EPERM); raw UPIU returns the submission refusal before copying |
| S24 | The model made check, compose and submit atomic, had a single recovery actor, and no PM or SSU | Replaced by `ufs-devcmd-failstop-model.py` (below). PM and SSU are out of scope per the ruling |

### Host model: `tools/testing/crownlte/ufs-devcmd-failstop-model.py`

It replaces `ufs-devcmd-latch-model.py`. Every step is separate:
- lock, check, compose, ring;
- the doorbell clear;
- the clear attempt and the locked timeout decision;
- the IRQ and poll claim, then delivery;
- one `ufshcd_hba_stop()`, succeeding or failing.

Actors: two submitters (one holds `dev_cmd.lock` at a time, across the wait), the controller
(completes at any time or never), the IRQ and poll completers, and the stop.

It checks:
- **P1.** Nothing is composed while the controller may own the slot, or while an old completion
  is between claim and delivery.
- **P2.** A late completion never panics.
- **P3.** A waiter gets only its own completion.
- **P4.** After a failed clear with the doorbell still set, the only next step is panic.
- **P5.** A failed stop with the doorbell set panics.
- **P6.** A request is claimed at most once.
- **T.** No stuck state.

Result: **PASS**, 1,568 states. Each mutant breaks its intended property:
- re-read removed (panic on any pending bit): P2;
- upstream timeout handling, no panic: P4;
- late completion delivered without claiming: P3;
- no panic on a failed stop: P5;
- re-read and claim not atomic with the completers: P6.

**Limits.** The model leaves out MCQ (still refused), PM, SSU and error-handler liveness (out of scope
above). It also does not model the hardware response contents.

### Build and tests (Fix round 4)

- **Build:** `make O=/mnt/ssd/ufsq-out ARCH=arm64 LLVM=-18`, int16 config unchanged:
  - rc 0, 0 warnings;
  - W=1 on `ufshcd.o` gives 0 warnings;
  - a re-make compiles nothing.
- **Image** sha256 `7089e2e5cc9607ab4c608a10c5cebc23cb0897c4e60446350f5858ee197edef8` (33,677,320 bytes). It replaces `427fe561...` for the first trial.
- **Host tests:**
  - `ufs-query-guard-test.sh` PASS (268,501,009 checks, 5 allowed writes, 5/5 mutants caught);
  - `ufs-ro-guard-test.sh` PASS;
  - `ufs-devcmd-failstop-model.py` PASS (5/5 mutants, each by its intended property).
- **What the first trial should look for:**
  - the self-test PASS line;
  - no `ufs diag: device-management slot` emergency line, and no panic;
  - no `ufs diag guard: refused` line on boot, suspend and resume.

## 12. Fix round 5 (Sol 6.2 R4 on `ca0d30333`)

R4 confirmed:
- the late-completion claim is sound against the IRQ and blk-mq poll: no double claim, no lost
  wakeup, no use of the stack waiter after return;
- no false panic in serialized suspend, resume and shutdown, by inspection;
- the panic sites run in task context with the UFS spinlocks released;
- with the property absent, behaviour is identical to upstream apart from the RTT gate;
- the allowlist, encoder, dry run, self-test, -EPERM, RPMB and raw-UPIU handling are intact;
- the tests (268,501,009 and 3,101,876 checks) and the model (1,568 states, 5/5) pass.

### S25: the `ufshcd_hba_stop()` check is removed

**Finding.** `ufshcd_hba_stop()` writes HCE, drops `host_lock`, polls HCE, and only then samples the
doorbell. Neither read is tied to that disable attempt. With an overlapping reset (the PM resume reset
and the error handler's PM shortcut), the panic could fire on a healthy NOP OUT of a later controller
run.

**Ruling: evaluate removing the check.** The argument holds, so the check is removed and
`ufshcd_hba_stop()` is upstream again. No generation machinery.
1. **Only a lock holder rings.** The reserved doorbell bit is set only by `ufshcd_issue_dev_cmd()`
   (`ufshcd_send_command()` on `hba->reserved_slot`). Every caller holds `dev_cmd.lock` (section 11
   lists them) and keeps it while it waits in `ufshcd_wait_for_dev_cmd()`.
2. **The waiter never returns while its doorbell bit is set.** It leaves only by:
   - *delivery*, after a completer claimed its bit:
     - `ufshcd_poll()` claims only bits whose doorbell is clear;
     - the LU-reset handler delivers only after its own clear succeeded, or after it re-reads the
       doorbell as clear;
     - the late-completion path claims only with the doorbell clear;
   - *a successful clear*: `ufshcd_clear_cmd()` returns 0 only once the doorbell bit reads clear;
     the waiter then drops its pending bit and returns -EAGAIN;
   - *the diagnostic decision*: pending bit and doorbell still set means panic.

   When its bit was claimed by someone else, it waits again; it does not return.
3. **The SDB LU-reset path.** `ufshcd_eh_device_reset_handler()` touches the reserved tag on a reset
   of LUN 0, because device commands use LUN 0 in their `lrb`. Under `outstanding_lock` it claims the
   bit whatever the doorbell, then calls `ufshcd_clear_cmd()`. On success it delivers. On failure it
   puts the bit back if the doorbell still reads set, and delivers otherwise.
   - While it holds the claim, the waiter sees "not pending" and waits again.
   - After a put-back, the waiter's next decision sees the bit pending. It then panics if the
     doorbell is set, or claims a late completion if it is clear.

   So the waiter's decision stays correct.
4. **Recovery traffic needs the lock.** The reset path's own device commands (NOP OUT, fDeviceInit,
   ...) take `dev_cmd.lock`, so none can be composed while a waiter is still deciding.

**Conclusion.** A reserved doorbell that is set at a (failed) stop always has a live waiter holding
`dev_cmd.lock`. That waiter's own timeout decision covers the case: it sees the doorbell cleared (late
or forced completion) and delivers, or it panics. The stop check added nothing but the S25 false
panic.

### S26: what fail-stop actually ends in (doc corrected; restart not fixed here)

`panic()` calls `emergency_restart()`, which bypasses restart preparation. The priority-255 diagnostic
restart guard (`exynos9810-diagnostic-restart.c`) refuses an unprepared restart and stops the
notifier chain. So `panic=30` does not guarantee a board reset. The CL0 watchdog can still reset the
board, but its arm can be refused at boot, and the driver stops it for s2idle.

**What fail-stop ends in.**
- A **halted kernel**. The board resets only if the watchdog is armed at that moment; otherwise the
  owner force-restarts the phone.
- **Storage safety holds either way.** After the panic nothing more is composed or sent, and nothing
  in a halted kernel issues UFS commands.
- This is acceptable **only as a double-fault outcome**: an uncleared device-management request means
  the link has already failed.
- **Scope of that statement** (Fix round 6, S31): it is about this reserved-slot guard only. It is not
  a claim about every panic on a trial. The pre-existing Exynos9810 `panic_on_fatal` module parameter
  (`ufs-exynos9810.c:1132`, default `true`) panics on the first `UFS_EVT_FATAL_ERR` event
  (`exynos_ufs_event_notify()`, raised from the fatal-interrupt path, `ufshcd_check_errors()`). That
  can happen before any device-management waiter reaches its timeout decision, on a single fault.
- **Effective trial setting unverified.** The trial DTB bootargs (`09d59e45`: `panic=30 ro
  sched_verbose no_console_suspend firmware_class.path=/vendor/firmware`) carry no `panic_on_fatal`
  override, so the compiled default applies at boot. Whether the trial PID1 or ramdisk changes the
  0644 parameter at runtime has not been checked. The restart caveats above apply to that panic too.

A panic-safe restart path for all trial kernels is a separate investigation. Sections 1 and 11 are
corrected.

### S27: model extended

`tools/testing/crownlte/ufs-devcmd-failstop-model.py` now has:
- **Split stop.** `ufshcd_hba_stop()` is two steps: write HCE=0 (the doorbell clears, or the disable
  does not take), then a later HCE poll that can observe a newer state. A competing re-enable can run
  in between. The stop never panics.
- **LU-reset path.** Claim of the LUN-0 reserved tag whatever the doorbell, clear, then put-back or
  delivery as separate steps.
- **Two requests per submitter.** Submitter B also stands for the error handler's NOP OUT.
- **Pre-check panic is a failure** (P0).
- **New properties:**
  - P2 every panic is justified: the waiter's decision on its own pending request after its own
    failed clear, with its doorbell set;
  - P3 a waiter gets its own completion at most once;
  - P7 a waiter never returns while its request is claimed but undelivered, pending, or in the
    doorbell.
- P1, P4 and T are kept.

Result: **PASS**, 9,065 states. Each mutant breaks its intended property:
- noreread: P2;
- upstream timeout, no panic: P4;
- late completion not claimed: P3, delivered twice;
- re-read and claim not atomic: P3, delivered twice;
- **stalestop**, the round-4 stop check: P2, panic on a newer run's healthy request (S25);
- **earlyreturn**, a waiter returning while a claimed completion is undelivered: P7.

### S28: a late completion goes through the normal completion path

On a pending bit with the doorbell clear after a failed clear, the waiter:
- claims the bit under `outstanding_lock`, exactly as `ufshcd_poll()` does;
- keeps `dev_cmd.complete` published;
- calls `ufshcd_compl_one_cqe()` outside the spinlock (monitor timestamp,
  `trace_android_vh_ufs_compl_command()`, `complete()`);
- consumes the result through the regular wait path (`goto retry`; the completion is already done).

Logging:
- "failed to clear tag" is printed only for the unrecovered outcome, just before the panic. A late
  completion logs one warning instead.
- With the property absent, the upstream line is printed unchanged, before the lock.

### Build and tests (Fix round 5)

- **Build:** `make O=/mnt/ssd/ufsq-out ARCH=arm64 LLVM=-18`, int16 config unchanged:
  - rc 0, 0 warnings;
  - W=1 on `ufshcd.o` gives 0 warnings;
  - a re-make compiles nothing.
- **Image** sha256 `2a87dff95d6067d2286812d5d79d0379f9c922ecf3d77d97afa4d17ebc6c9c6d` (33,677,320 bytes). It replaces `7089e2e5...` for the first trial.
- **Host tests:**
  - `ufs-query-guard-test.sh` PASS (268,501,009 checks, 5 allowed writes, 5/5 mutants caught);
  - `ufs-ro-guard-test.sh` PASS (3,101,876 checks);
  - `ufs-devcmd-failstop-model.py` PASS (9,065 states, 6/6 mutants, each by its intended property).

## 13. Fix round 6, final (Sol 6.2 R5 on `19b844229`): model and docs only

R5 verified in the source:
- **S25 ownership and return paths:** the sole doorbell writer, every device-management call site,
  the LU-reset claim and put-back, that SCSI abort cannot reach the reserved tag, the waiter's return
  paths, failed clear with the doorbell set leading to panic, and no reuse afterwards;
- **S28 delivery:** no double delivery, no lost wakeup, no lock cycle;
- **MCQ** is unreachable on this host and refused by the pre-check;
- with the property absent, behaviour is identical to `e98ad47f0` apart from the RTT gate.

In R5's words: "I found no remaining software path that reuses an owned reserved slot." The owner
accepts the branch with the fixes below. **No kernel code changes in this round**, so the Image is
unchanged.

### S29: signalling and return are separate model steps

`ufs-devcmd-failstop-model.py` changes:
- **Signal only.** A completion step (IRQ, poll, LU reset, or the waiter's own late
  `ufshcd_compl_one_cqe()`) now only signals: `complete()` on the still-published
  `dev_cmd.complete`.
- **Consume and return separately.** The waiter then consumes it (`dev_cmd.complete = NULL`, OCS,
  response) and returns in its own step. It holds `dev_cmd.lock` until that return.
- **Signal during the clear.** A completion can be signalled while the timed-out waiter is still
  inside `ufshcd_clear_cmd()`. The waiter then sees its bit claimed, waits again, and consumes the
  completion at once (as `wait_for_completion_timeout()` returns at once).
- **Every return goes through P7:** consume, -EAGAIN, and any mutant's return.
- **P1 extended:** it also covers a signalled but not yet consumed completion.

### S30: reporting and acceptance

- **Reporting.** Each mutant line now lists every property it hits. Acceptance is "the model has no
  violation, and each mutant hits its intended property".
- **T** is documented as a **dead-end check**: every reachable state that is neither final nor
  panicked has a step. It is not a liveness or fairness proof.

| Mutant | Intended | Properties hit |
|---|---|---|
| noreread | P2 | P2 |
| nopanic | P4 | P0, P1, P3, P4, P7, T |
| noclaim | P3 | P0, P1, P3, P7, T |
| split | P3 | P1, P3, P7, T |
| stalestop | P2 | P2 |
| earlyreturn | P7 | P0, P1, P3, P7, T |

Result: **PASS**, 10,325 states, 0 violations; 6/6 mutants hit their intended property.

### S31: documentation

- Section 11's description of the pending branch is updated for S28: `dev_cmd.complete` stays
  published on the late branch and is cleared only on the panic branch.
- Section 12's double-fault statement is scoped to the reserved-slot guard. The pre-existing
  `panic_on_fatal` panic is noted, and its effective trial value is marked unverified.

### Final state

- **Kernel code:** unchanged since `19b844229`.
- **Image** sha256 `2a87dff95d6067d2286812d5d79d0379f9c922ecf3d77d97afa4d17ebc6c9c6d`
  (33,677,320 bytes), confirmed by a re-make after this commit.
- **Host tests:**
  - `ufs-query-guard-test.sh` PASS (268,501,009 checks, 5/5 mutants);
  - `ufs-ro-guard-test.sh` PASS (3,101,876 checks);
  - `ufs-devcmd-failstop-model.py` PASS (10,325 states, 6/6).
- **Before the first trial**, check:
  - the self-test PASS line;
  - no `ufs diag: device-management slot` emergency line;
  - no `ufs diag guard: refused` line on boot, suspend and resume;
  - `specification_version` reads `0x0210`.
