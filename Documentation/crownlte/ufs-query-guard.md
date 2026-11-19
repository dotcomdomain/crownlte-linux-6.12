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

At that point the request is already composed in the UTP command descriptor. The guard reads the
bytes that would go on the wire (transaction code, query function, opcode, IDN, index, selector), not
the caller's intent, and checks them with the pure policy `ufshcd_read_only_devman()` in
`ufshcd-readonly.h`. A refused request returns **-EPERM** before `dev_cmd.complete`, the trace point and
the doorbell, so nothing is sent.

The refusal is logged once per (opcode, idn):

```
ufs diag guard: refused query: function 81 opcode 04 idn 0c index 00 selector 00, not sent (-EPERM, logged once per opcode and idn; 1 refused so far)
```

A non-query transaction (for example an advanced RPMB COMMAND UPIU) is logged once per transaction
code as `ufs diag guard: refused UPIU: transaction 01, ...`. Run sheets can grep `ufs diag guard: refused`.

`ufshcd_issue_devman_upiu_cmd()` ignores the return value of `ufshcd_issue_dev_cmd()` by design. It
therefore runs the same check itself first and returns -EPERM instead of an empty response.

UFS BSG stays compiled out (`# CONFIG_SCSI_UFS_BSG is not set`); the raw and RPMB paths are covered
anyway. Task-management requests (ABORT TASK, LU RESET and the like, on the UTMR doorbell) are not
device-management UPIUs and are not filtered. They change no device configuration.

The gate is `ufshcd_crownlte_diag()`. Its expression is the one `ufshcd_queuecommand()` used before,
now shared by the SCSI guard, the query guard and the RTC gating below. Every current crownlte DTB has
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
| U13 WRITE_DESC, raw UPIU, advanced RPMB | BSG compiled out. If built: -EPERM to the BSG caller. |

Callers that use the `_retry` wrappers make three attempts on a refusal and log their usual final
error. The guard line itself appears once per (opcode, idn). None of the refused writes is on the
init or resume path of a UFS 2.1 device. The allowlisted writes behave exactly as before, so init,
suspend (`ufshcd_disable_auto_bkops()`) and resume (`ufshcd_bkops_ctrl()`, ICC level and fDeviceInit
on a reset-and-restore) are unchanged.

## 4. Boot self-test

`ufshcd_crownlte_query_selftest()` runs once at the end of `ufshcd_async_scan()` after the first
successful probe and LU scan of a diagnostic host. That is late: after PID1 releases the held probe.
It takes `host_sem` and a runtime-PM reference, then does the following:

1. It reads bMaxNumOfRTT and bActiveICCLevel for real. These are allowed queries.
2. It switches its own task into a dry run and makes four requests through the normal query API:
   - WRITE_ATTR bMaxNumOfRTT with the value just read, through `ufshcd_query_attr()`. Must return -EPERM.
   - TOGGLE_FLAG fBackgroundOpsEn, through `ufshcd_query_flag()`. Must return -EPERM.
   - WRITE_DESC of the Device descriptor (IDN 0, read-only on the device), through
     `__ufshcd_query_descriptor()`. Must return -EPERM.
   - WRITE_ATTR bActiveICCLevel with the value just read, through `ufshcd_query_attr()`. This one is
     allowlisted: it must return -EINPROGRESS ("allowed, stopped by the dry run").
3. It counts the UPIUs that `ufshcd_issue_dev_cmd()` really sent for this task. The count must be
   2 after the reads and still 2 at the end.

It prints exactly one line, which the run sheets grep. The attribute values below are examples; -1 is
-EPERM and -115 is -EINPROGRESS:

```
ufs diag guard self-test: PASS (dry run: WRITE_ATTR bMaxNumOfRTT=0x2 -1, TOGGLE_FLAG fBackgroundOpsEn -1, WRITE_DESC DEVICE -1, expect -1; allowlisted WRITE_ATTR bActiveICCLevel=0x.. -115, expect -115; reads 0 0; UPIUs sent by the test 2 after the reads, 2 at the end, expect 2 and 2)
```

Every other outcome prints `ufs diag guard self-test: FAIL (...)` at KERN_ERR with the same fields.
That includes "FAIL (not run: host not operational)" when the host is not usable. If a read fails,
the write that depends on it is not attempted and the line says FAIL.

**Why the dry run cannot reach the device.**

- **Marker scope.** `hba->crownlte_qst_task` and `crownlte_qst_dry_run` are written only by the
  self-test, for its own task. Every query in 6.12 runs synchronously in the caller's task, so the
  marker `crownlte_qst_task == current` matches the self-test's own requests and no others.
- **Where the dry run stops.** The first statement of `ufshcd_issue_dev_cmd()` is the dry-run branch.
  For the marked task in a dry run, it computes the guard's verdict (without logging) and returns that
  verdict, or -EINPROGRESS when the guard allows the request. It returns in every case, before the
  guard's real branch, `dev_cmd.complete`, the trace point and `ufshcd_send_command()`. The doorbell
  is not reachable from it whatever the guard decides.
  - A broken guard therefore makes a refused request come back -EINPROGRESS: the self-test reports
    FAIL, and still nothing has been sent.
  - The positive control (bActiveICCLevel) shows that the stop does not depend on a refusal.
- **What it shares with a real write.** Everything before the doorbell is the same as a real write:
  the same API functions, `ufshcd_dev_man_lock()`, `ufshcd_compose_dev_cmd()` into the real reserved
  slot's descriptor, and the same policy function on the same composed bytes.
- **Counting.** `crownlte_qst_sent` is incremented for the marked task right before
  `ufshcd_send_command()`. The two real reads prove that the counter sees this task's UPIUs (2 after
  the reads). It must not move during the dry run (2 at the end).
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
- **Existing test.** `ufs-ro-guard-test.sh` (SCSI policy) is unchanged and still passes.
- **Build:** `make O=/mnt/ssd/ufsq-out ARCH=arm64 LLVM=-18` with the int16 config (sha256
  `31502178...`, olddefconfig identical):
  - rc 0. The 73 warnings are all the known vendor bcmdhd ones, and none is from the change.
  - W=1 on `ufshcd.o` and `ufs-sysfs.o` gives 0 warnings.
  - A re-make compiles nothing.
  - Image with both commits applied, sha256 `a2a550092cf5443f34a0c98f1fe23c13ad08c60fc4abfc55a954cb7390e8ab1b`
    (33,677,320 bytes).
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
- `CONFIG_SCSI_UFS_BSG` is turned on. It is covered, but it is a new userspace path.
