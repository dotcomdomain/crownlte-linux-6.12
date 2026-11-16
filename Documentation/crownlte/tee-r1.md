# TEE R1: read-only RPMB relay and SWd log (crownlte-tee-r1)

Status: build-only, 2026-11-16. Nothing here has run on the phone. Sol review R1 = CHANGES
(S1 blocker: SWd log reader double fetch; S2: guard counters per attempt; S3: R1-b started the
gatekeeper after a failed keymaster client). All three are fixed below (section 10). Sol review
R2 = CHANGES: S1 and S2 are resolved (read-only property re-confirmed, including bsg/SG_IO), and
one finding remains (S3: a late fatal line could still slip into the next client launch). Fix
round 2 adds the kernel sticky STOP latch (section 3b) and a sticky gate inside every launch
(section 11). Sol review R3 = CHANGES: the read-only property, the latch locking, the cleanup
and the DTB isolation are confirmed, and three kernel enforcement windows remain. Fix round 3
closes them (section 12). Sol review R4 = CHANGES: R3 S3/S5 resolved, the SWd route audit
confirmed; one finding (S6, the NQ lock wait) keeps R2-S3/R3-S4 open end to end. Fix round 4
moves the final check to NQ admission, ordered with the latch (section 13). Sol review R5 =
APPROVE, with one nit (in-flight undercount) fixed in round 5 (section 14).
Base: `crownlte-integration-14` f7647c1e7 (int14 r6, Sol-approved, hardware PASS).
`crownlte-tee-3` 22a6b88cc (MobiCore driver, session, blob and registry guards) is already
an ancestor of f7647c1e7, so nothing had to be merged.

## 1. Why

T3a2/T3b0 on hardware (2026-11-06/07):
- The secure world (SWd) loaded the sec driver FFFF..01 and TIMA d..0a.
- It refused CryptoManager d..16, the keymaster TA ffff..3e and the gatekeeper TA 0813..00 with
  MCP 32 `MC_MCP_RET_ERR_DOWNGRADE_NOT_AUTHORIZED`.

Research (`roadmap/tee-rollback-rpmb.md`, about 80% confidence):
- The refused blobs are the ones with MCLF `service_version` > 0.
- The SWd keeps their anti-rollback records in RPMB, which it can only reach through the 4.9
  `ufs-srpmb` relay. That relay is SMC 0x82003811 plus a shared buffer (WSM) plus SPI 460.
  6.12 does not have it.
- At boot, 4.9 does only RPMB reads (15-20 `READ_DATA`, at driver load and keymaster open).
  Writes appear only at lock-screen unlock (gatekeeper).

Owner decisions (2026-11-07):
- R1 is approved: a read-only relay first, with R0 (SWd log) folded in.
- Write policy (b) comes later, as its own stage with its own review: address-allowlisted
  gatekeeper writes derived from logged 4.9 behaviour.
- **R1 has no write path.**

## 2. What R1 adds

| piece | where | default |
|---|---|---|
| read-only relay | `drivers/ufs/host/crownlte-srpmb-ro.c`, policy `crownlte-srpmb-ro-policy.h`, Kconfig `SCSI_UFS_CROWNLTE_SRPMB_RO` | probes only on a `samsung,ufs-srpmb-ro` DT node |
| UFS guard exception | `drivers/ufs/core/ufshcd-readonly.h` `ufshcd_rpmb_read_command()`, `ufshcd.c` `ufshcd_crownlte_rpmb_ro()` | effective only for commands carrying the relay tag |
| relay tag | `include/scsi/scsi_cmnd.h` `SCMD_CROWNLTE_RPMB_RO`, cleared per request in `scsi_initialize_rq()` | none |
| guard counters | `struct ufs_hba` `crownlte_rpmb_{out_checked,in_checked,refused,out_submitted,in_submitted}` | 0 |
| SWd log forwarding | `MobiCoreDriver/main.c` DT `samsung,tee-swd-log` → `mc_logging_enable()`; reader `mc_log_drain()` in `logging_reader.h` (one header snapshot per run) | off (as 4.9) |
| sticky STOP latch | `MobiCoreDriver/r1_stop.h` (pure), `main.c` (`crownlte_tee_r1_stop()`, `mc_r1_stop_check()`, sysfs `r1_stop`), checks in the guard entry points, `mcp.c` `mcp_cmd()` and `iwp.c` `iwp_cmd()`; triggers in `logging.c`, `mcp.c`, `crownlte-srpmb-ro.c`, `ufshcd.c` via `include/linux/crownlte-tee-r1.h` | armed only by DT `samsung,tee-r1-stop` |
| R1 trial DTBs | `exynos9810-crownlte-tee-r1.dtsi`, `romram-v23a-int14-tee-r1a.dts`, `-tee-r1b.dts` | only these two DTBs |
| config | `arch/arm64/configs/crownlte-tee-r1.config` = `crownlte-int14.config` + `CONFIG_SCSI_UFS_CROWNLTE_SRPMB_RO=y` (the relay depends on `TRUSTONIC_TEE=y`; the config is unchanged) | |

**No other DTB changes.** The daily DTB `exynos9810-crownlte-int14.dtb` and the int14
trial, -rtc, -nfcbl, -deep and -rtc-deep DTBs compile byte-identical to r6
(`/mnt/ssd/int14-tools/dtb-r6`). Without the node the relay never probes, sends no SMC and
requests no IRQ. Its only effect is the guard exception, which passes nothing without the
relay's tag.

The R1 DTBs differ from `romram-v23a-int14` in four places (decompiled diff):
- `model`;
- `/tee`: okay, SPI 233 rising, self-test report at 110 s, session guard, the FSD2 and
  DebugSession allow list, the pins, `samsung,tee-swd-log`, `samsung,tee-r1-stop`;
- the new root node `/ufs-srpmb`: `samsung,ufs-srpmb-ro`, SPI 460 (0x1cc) rising,
  `samsung,ufs` = the existing phandle 0x6f of `/soc@0/ufs@11120000`.

Pins (the T3a-2 / T3b-0 values, unchanged):
- r1a drivers: sec 7f64cbdd, TIMA a78e0c87, CryptoManager baa9a8cd.
- r1a trustlet: keymaster 40dbc984.
- r1b: r1a plus the gatekeeper trustlet 5062a6b0.

## 3. The relay, step by step (4.9 `drivers/scsi/scsi_srpmb.c` + `scsi_ioctl.c`)

1. **Probe.**
   - Resolve the `samsung,ufs` phandle to the UFS platform device.
   - Map the IRQ and take the GIC hwirq (SPI 460 → 492) for the SMC, as 4.9 did.
   - Allocate the WSM with `dma_alloc_coherent`: 24-byte header + 32 KiB (4.9 size),
     non-coherent node, so the mapping is non-cacheable as on 4.9. Probe fails if the DMA
     handle is not the CPU's physical address or the device sits behind an IOMMU.
   - Allocate the private 512-byte frame buffer and the private 16 KiB answer buffer, the
     `srpmb_wq` workqueue (WQ_MEM_RECLAIM | WQ_UNBOUND | WQ_HIGHPRI, max_active 1, as 4.9)
     and the `srpmb` wakeup source.
2. **Attach.** A delayed work polls every 500 ms. With `device_trylock` on the UFS device,
   once it is bound, it looks up the RPMB W-LUN `scsi_device` (SCSI LUN 0xC144 = UPIU 0xC4)
   and keeps a reference. In ROM-RAM the UFS host only binds after the PID1 handshake
   releases it.
3. **Go live** (4.9 order):
   - one REQUEST SENSE on the W-LUN (4.9 `wlun_clr_uac`; opcode 0x03 was always allowed by
     the guard);
   - `request_irq(IRQF_TRIGGER_RISING)` and the PM notifier;
   - `arm_smccc_smc(0x82003811, wsm_pa, hwirq)`.

   If the SMC returns non-zero, the IRQ and notifier are released, the state is `failed: smc`,
   and the WSM stays allocated (memory offered to the SWd is never freed). On success the
   state is `ready`.
4. **IRQ:** status ← `0xDCDC` (IN_PROGRESS), queue work (as 4.9).
5. **Work:**
   - Take one snapshot of `type` and `data_len`, then `rmb`.
   - Copy the first 512 bytes of the frame area into the private buffer.
   - Classify with `srpmb_ro_classify()`.
   - Refusal: log it, write the 4.9 error status, issue no SCSI command.
   - Read: as 4.9 `READ_DATA`, including its WSM side effects (`cmd`, `outlen`, `inlen`):
     1. SECURITY PROTOCOL OUT of the private frame, 512 bytes;
     2. zero the frame area for `data_len`;
     3. SECURITY PROTOCOL IN of `data_len` into the private buffer;
     4. copy back, `wmb`, status `0xBABA` (PASSED).

     The status on an OUT failure is 0x609; on an IN failure, 0x60A.
   - SCSI execution uses `scsi_execute_cmd` with runtime-PM get/put, 60 s timeout and 5
     retries (4.9 values). UNIT ATTENTION is retried up to 3 times.
6. **Suspend** (4.9 notifier): PREPARE flushes the queue and writes status 0x60C; POST writes 0.
   Between them, requests are answered 0x60C without SCSI. ROM-RAM does not suspend.

### Policy (`crownlte-srpmb-ro-policy.h`)

| WSM type | frame type (bytes 510-511) | data_len | decision | status |
|---|---|---|---|---|
| 3 READ_DATA | 0x0004 Authenticated Data Read | 512..16384, whole frames | **served** | 0xBABA / 0x609 / 0x60A |
| 3 | 0x0001 key programming | any valid | refused `frame-key-programming` | 0x609 |
| 3 | 0x0002 counter read | any valid | refused `frame-counter-read` | 0x609 |
| 3 | 0x0003 authenticated write | any valid | refused `frame-auth-write` | 0x609 |
| 3 | 0x0005 result read | any valid | refused `frame-result-read` | 0x609 |
| 3 | 0x0006 device configuration | any valid | refused `frame-dev-config` | 0x609 |
| 3 | anything else | any valid | refused `frame-other` | 0x609 |
| 3 | any | 0, not a multiple of 512, or > 16384 | refused `read-bad-length` | 0x608 |
| 1 GET_WRITE_COUNTER | any | any | refused `wsm-get-write-counter` | 0x602 |
| 2 WRITE_DATA | any | any | refused `wsm-write-data` | 0x605 |
| other | any | any | refused `wsm-unknown-type` | 0x60B |

The status codes are 4.9's codes for a failed command of that kind. Unlike 4.9, an unknown
type gets an answer (4.9 left it IN_PROGRESS). 16 KiB is 4.9's effective limit:
`MAX_BUFFLEN` bounded every 4.9 transfer.

The frame's block count is logged, not enforced. A mismatch against `data_len` is harmless
for a read, and refusing it could break a pattern 4.9 served.

### Where the write path is absent (read-only by structure)

- The driver has **no handler** for WSM type 1 or 2. Both are classified and answered with an
  error status before any SCSI command exists.
- It has **no RPMB frame builder.** 4.9 built the RESULT_READ_REQ (0x0005) after a write;
  nothing here creates or modifies a frame.
- The **shared buffer never reaches the SCSI layer.** OUT always sends the private 512-byte
  copy that was classified; the SWd cannot change it after the check.
- There is **one executor, `srpmb_ro_exec(s, out, len)`**. Its only callers are
  `srpmb_ro_send_read_request()` (OUT, fixed length 512) and `srpmb_ro_receive()` (IN).
  - `srpmb_ro_send_read_request()` re-checks that the copy is 0x0004 immediately before
    sending; this check is unreachable by construction.
  - The CDB comes from `srpmb_ro_cdb()`: protocol 0xEC, specific 0x0001, the given length.
- **Independent second check in the UFS guard** (`ufshcd_rpmb_read_command()`). A SECURITY
  PROTOCOL command passes only if all of these hold:
  - the target is the RPMB W-LUN;
  - the command carries `SCMD_CROWNLTE_RPMB_RO`;
  - the CDB is exactly 0xEC/0x0001, no INC_512, control 0, and the transfer length equals the
    buffer length;
  - OUT: 512 bytes, and the frame type **read from the scatterlist the controller will DMA**
    (`sg_pcopy_to_buffer`, bytes 510-511) is 0x0004;
  - IN: 512..16384 bytes in whole frames.

  Everything else is rejected with the existing `diagnostic rejects SCSI opcode %02x` line and
  DATA PROTECT sense, and counted in `guard_refused`.
- **The tag cannot be forged from user space.** `scsi_initialize_rq()` clears it for every
  new request (`scsi_alloc_request`: bsg, SG_IO, sd), and only the relay passes it through
  `scsi_exec_args.scmd_flags`. Even a tagged command can only be an 0x0004 OUT or an IN.
  The ROM-RAM runner also checks that `/dev/bsg` and `/dev/sg*` are absent.
- Key programming (0x0001), counter reads (0x0002 frames and WSM type 1), writes (0x0003 and
  WSM type 2), result reads (0x0005) and 0x0006 are refused **twice**: by the relay before
  SCSI, and by the guard if anything ever got that far.

The rest of the UFS write guard is unchanged: no data-out command other than this exact 0x0004
frame OUT reaches any LU.

### Logging and counters

Kernel log, device `crownlte-srpmb-ro ufs-srpmb` (never nonce, MAC or data):

```
TEE R1 read-only RPMB relay: SPI hwirq 492, UFS 11120000.ufs; serves Authenticated Data Read (0x0004) only, refuses every other request
waiting for the UFS RPMB W-LUN (11120000.ufs)
RPMB W-LUN 0:0:0:49476 found
REQUEST SENSE on the RPMB W-LUN: 0
ready: WSM 0x<pa> (32792 bytes) hwirq 492 registered, reads only (Authenticated Data Read 0x0004)
#<n> read addr 0x<addr> blocks <count> len <bytes>: ok (status 0xbaba)
#<n> REFUSED <name>: wsm type <t> frame 0x<ffff> addr 0x<addr> blocks <count> len <bytes> -> status 0x<code>
```

sysfs `/sys/bus/platform/devices/ufs-srpmb/`:
- `state`: `waiting`, `ready`, or `failed: <reason>`;
- `ready`: 0/1;
- `stats`: one line:

```
irqs= served= reads_ok= reads_failed= out_sent= in_sent= refused= wsm_counter= wsm_write= wsm_unknown=
read_len= frame_key= frame_counter= frame_write= frame_result= frame_config= frame_other= suspended=
guard_out_checked= guard_in_checked= guard_refused= guard_out_submitted= guard_in_submitted=
```

The counters measure three different things (Sol R1-S2):

| level | counters | counted when |
|---|---|---|
| logical command | `out_sent`, `in_sent` (relay) | once per `scsi_execute_cmd()` the relay makes; each served read is exactly one OUT and one IN |
| validated attempt | `guard_out_checked`, `guard_in_checked`, `guard_refused` | every `ufshcd_queuecommand()` call that evaluates a SECURITY PROTOCOL command. A HOST_BUSY requeue, a UNIT ATTENTION retry or an error-handler retry is validated again, payload included, and counted again |
| submission | `guard_out_submitted`, `guard_in_submitted` | a relay-tagged command handed to the controller (`ufshcd_send_command()`; the kind is taken before the send, because the command may complete and be reused right after it) |

On a clean run, `submitted >= logical` (every successful command reached the device at least
once) and `checked >= submitted` (every submission was validated in the same queue attempt).
The differences are retries and requeues; they are reported and are not a failure.

TEE driver: `SWd log forwarding on (samsung,tee-swd-log)`, then SWd lines as `mtk|...` (Kinibi
kernel) and `<source>|...` (TAs and drivers).
- The forwarded lines are SWd-controlled text. Treat trial logs as private, as with the other
  packs.
- The SWd owns the whole trace buffer, header included. `mc_log_drain()` (Sol R1-S1):
  - fetches `version`, `length` and `head` exactly once per run (`READ_ONCE`) into a snapshot;
  - validates the snapshot together with the normal-world tail: length within
    8..(allocation − 12), head and tail message boundaries with `p + 8 <= length`;
  - wraps with the snapshot length only, which keeps that invariant for every position read;
  - copies each whole 8-byte message into a local struct before decoding it;
  - emits at most one buffer's worth per run.
- A bad version or snapshot stops forwarding (`Bad log data ...` / `Bad log header ...`) and
  leaves the tail unchanged.
- `mc_logging_run()` reads head once, as a scheduling hint only. The self-test view
  (`mc_logging_get_selftest_info()`) only reports the header values.

## 3b. Sticky STOP latch (Sol review R2-S3)

A user-space check cannot stop an open that starts right after it. The STOP state is therefore
held in the kernel, at the TEE-open boundary.

- **Armed** only by DT `samsung,tee-r1-stop` on the TEE node (only `tee-r1.dtsi` sets it).
  Without it the latch never latches and never refuses, and every other DTB is byte-identical
  to r6. Boot line: `tee r1-stop: armed (samsung,tee-r1-stop): ...`.
- **Triggers**, via `crownlte_tee_r1_stop(what, detail)`:
  - the relay refused a request (any decision), a served read failed, or a request arrived
    during suspend;
  - the UFS guard refused a SECURITY PROTOCOL command;
  - MCP result 32 (`DOWNGRADE_NOT_AUTHORIZED`) on any command;
  - a forwarded SWd log line containing one of `check magic fail`, `Initialized magic number`,
    `partition ctx loading fail`, `RPMB work is out of retry_cnt`, `read data error in LDFW`,
    `write error in LDFW`, `error in CryptoManager F/W`, `exceed maximum SMC retry count`.

  A line cut by the 256-byte line buffer carries its last 31 bytes into the scan of the next
  line of the same source, so a pattern split by the cut still matches. A real line end or a
  source change does not join lines. The latch is set as soon as the scan matches, before the
  line is printed (Sol R3-S3).
- **Latched:**
  - one `tee r1-stop: LATCHED by <what>: <detail>; every new open-session, open-trustlet,
    LOAD_DRIVER and LOAD_CHECK is refused until reboot` line;
  - every new open is refused with `tee r1-stop: refused <what> by <comm>[<pid>] (latched by
    ...)`, first in the guard entry points (`mc_session_guard()`: open-session,
    gp-open-session, admin LOAD_CHECK; `mc_blob_guard_precheck()` and `mc_blob_guard()`:
    open-trustlet, admin LOAD_DRIVER) and again as the last step before every SWd call that
    starts or loads something new (Sol R3-S4/S5):
    - `mcp_cmd()` for OPEN_SESSION, CHECK_LOAD_TA and LOAD_TOKEN (classifier
      `mcp_cmd_r1_guarded()`), once on entry and once more after `queue_lock` is held, before
      the message is copied or the SWd notified;
    - `iwp_cmd()` for SID_OPEN_TA (the GP TA open), before the notification;
      `iwp_open_session()` unwinds on the error;
    - **finally at NQ admission** (Sol R4-S6), the last step before the SWd. Both callers mark
      their notification as start/load (`nq_session_notify_r1(..., r1_start)`). With
      `notifications_mutex` held, the STOP check and the admission (push to the NQ ring, or
      add to the overflow list) run under the latch spinlock
      (`mc_r1_stop_admit_begin/end()`), the same lock every trigger takes. So each
      start/load notification is either refused (-EPERM, nothing published, the caller
      unwinds) or admitted before the latch, with no window in between. Nothing sleeps under
      that lock.
    - **Admitted means in flight.** A start notification in the overflow list when STOP
      latches is delivered by the next flush. It was admitted before the latch, and it is
      counted (`inflight=`, with the latch observation, the ring push and the count in one
      latch-lock section, Sol R5-S1) and logged (`tee r1-stop: in-flight start notification 0x...
      delivered after the latch (admitted before it)`). Dropping it would leave the
      submitter waiting forever (the IWP wait is not interruptible).
    - A refused MCP start command leaves its message in the MCP buffer, never notified. The
      next MCP command (serialised by `queue_lock`) overwrites the buffer before its own
      notification.
  - nothing un-latches it, and the first reason is kept. Existing sessions may still close.
- **Paths into the SWd that stay allowed after STOP** (audit, Sol R3-S4): invoke, close and
  cancel on open GP sessions; `mcp_notify()` to an open legacy session; MCP CLOSE_SESSION,
  MAP, UNMAP, SUSPEND, RESUME, GET_VERSION and CLOSE_MCP; the fastcalls (init, info,
  mem_trace, nsiq, yield, swap_cpu), which only schedule. None of them starts or loads code.
  SID_OPEN_SESSION and SID_REQ_TA are never sent by this driver. LOAD_TOKEN is guarded although
  a token is data, not code (conservative).
- **State:** `/sys/module/mcDrvModule/parameters/r1_stop` (read-only):
  `armed=1 latched=0 triggers=0 refused=0 inflight=0 reason=none`.

## 4. Tests

`tools/testing/crownlte/srpmb-ro-test.sh` (host, ASan/UBSan) uses both policy headers verbatim.
**5,021,081 checks, 0 FAIL; mutants 29/29 caught** (unchanged by the S2 counter split).
- every WSM type (0..10, 16, 0x100, 0x80000003, 0xffffffff) × every frame type
  0x0000..0xffff: exactly one served pair (3, 0x0004);
- the relay model sends nothing for a refusal and exactly OUT+IN for a read;
- read-length boundaries (0, 1, 511..513, 16383..16385, 32768, 0xffffffff and others);
- status codes and names;
- frame-field offsets and byte order (little-endian 0x0004, the result field and bytes 0-1
  are not taken as the request);
- guard: every CDB byte × every value, cmd_len 0..16, 11 wrong LUNs, untagged, every wrong
  direction, buffer longer or shorter than the CDB, OUT frame type −1..0xffff, multi-frame
  OUT (the 4.9 WRITE_DATA shape) 1024..32768, IN 16896; the normal read-only list still
  refuses 0xA2/0xB5;
- 2M random requests: served ⇒ type 3, 0x0004, valid length.

Mutants weaken one rule each:
- relay serves 0x0001/2/3/5/6/other, ignores the frame type, serves WSM type 1/2/unknown;
- no maximum, minimum or whole-frame length check;
- request type read from bytes 508 or in the wrong byte order;
- refusal status PASSED or 0;
- guard without the frame, LUN, tag, protocol, buffer-length, direction or control-byte check;
- OUT of any length, IN without a maximum;
- SECURITY PROTOCOL in the normal read-only list;
- wrong CDB specific.

`tools/testing/crownlte/swd-log-test.sh` (host, ASan/UBSan; Sol R1-S1) uses `logging_reader.h`
verbatim on an exact-size allocation. A hostile secure world rewrites the header and messages
after every fetch and every copy. **21,375,915 checks, 0 FAIL; mutants 13/13 caught.**
- The review case: allocation 262144, length 262132, tail 262120, the length raised during the
  wrap and restored before the next check. Result: one copy, tail 0, and a later raised length
  is refused.
- Functional order and wrap for lengths 8..262132.
- 15 bad snapshots, an allocation smaller than the header, and 200000 random hostile drains over
  four allocation sizes.
- Checked every time: exactly 3 header fetches per drain, every copy inside the snapshot and
  the allocation, no copy for a bad snapshot, a valid tail afterwards.
- Mutants: the wrap or the loop re-fetches; each range, alignment, version or minimum check
  dropped; wrap at length; the allocation as the maximum; tail moved on error.

`tools/testing/crownlte/r1-stop-test.sh` (host, ASan/UBSan; Sol R2-S3) uses `r1_stop.h`
verbatim. **1,518 checks, 0 FAIL; mutants 12/12 caught.**
- every pattern, the required SWd lines and near misses;
- each pattern split at every position across a line-buffer cut (185 splits), with no join
  across a real line end or another source and no stale carry;
- unarmed: no trigger latches, nothing is refused;
- in-flight accounting: only after the latch, without touching the latch or the refusals;
- each kernel trigger kind latches; every open kind is refused afterwards; later triggers keep
  the first reason; no un-latch after 10,000 refusals; the reason is bounded.
- Mutants: re-latch overwrites, latch or refuse without the latch, one-shot un-latch, a
  dropped pattern, no or wrong carry, carry across sources or line ends, a short carry, the
  wrong reason. (Refuse-ignores-armed is equivalent and documented in the script.)

`tools/testing/crownlte/r1-boundary-test.sh` (host, ASan/UBSan; Sol R3-S3/S4/S5, R4-S6)
compiles the **real** functions, extracted from the kernel sources, against stubs
(`MobiCoreDriver/tests/r1-boundary-fixture.c`):
- `log_eol()`/`log_char()`;
- the NQ submission path: `notif_queue_full/push()`, `nq_notifications_flush(_nolock)()`,
  `nq_session_notify(_r1)()`, `nq_session_state_update()`;
- `iwp_cmd()`/`iwp_open_session()`;
- `mcp_cmd_to_string()`, `mcp_cmd_r1_guarded()`, `mcp_notify_r1()`, `mcp_cmd()`,
  `mcp_notify()`.

The last step before the SWd is therefore real code. **517 checks, 0 FAIL; mutants 18/18
caught.**
- S3: when the line completing a pattern is printed, STOP is already latched. This holds for a
  whole line and for a split at every position by the 256-byte buffer; benign lines do not
  latch.
- S4: a GP open that passed its first guard and is then delayed while STOP latches returns
  -EPERM and never reaches `nq_session_notify()`. The session leaves the list, both IWS slots
  are put and `iws_lock` is released. Every other IWP command still notifies after STOP.
- S6: STOP injected during the real `notifications_mutex` wait:
  - a GP open and each MCP start command are refused at admission and unwound, with nothing
    in the ring or the overflow list and the locks released;
  - when the SWd is poked next, the MCP buffer holds the following CLOSE, not the refused
    command;
  - a start notification admitted to the overflow list before the latch is delivered by the
    next flush and counted;
  - after the latch no start notification enters the list or the ring;
  - non-start notifications still flow;
  - no sleeping lock is taken under the latch lock.

  S6 mutants: no admission check, the check before the lock, a state update under the latch
  lock, the overflow flag dropped, IWP or MCP not marked as start.
- R5-S1: the barrier macros inside the real `notif_queue_push()` are hooks. A trigger injected
  between the slot write and the `write_cnt` publication of an overflow start entry is ordered
  after the publication (no late publication, no count). With STOP latched before the flush,
  the late publication is counted. A trigger during a direct admission push waits for the
  latch lock. Mutants: the count released before the push, start publications uncounted. The
  `iwp_cmd()`-level mutants are now equivalent (the NQ check refuses the same open), as the
  script notes.
- S5: STOP latching while `mcp_cmd()` waits for `queue_lock`:
  - OPEN_SESSION, CHECK_LOAD_TA and LOAD_TOKEN get -EPERM, the MCP buffer stays untouched and
    the SWd is not notified;
  - the locks are released and the MCP log shows FAILED/EPERM, with two STOP checks;
  - a latch before entry never takes the queue;
  - the other seven commands proceed;
  - the classifier is checked over 0..0x20.
- Mutants: latch after the print or never; no SID_OPEN_TA check, a check on every IWP command,
  or the check after the notification; no re-check after the lock, the re-check after the
  copy, or -ENOTCONN instead of -EPERM; no early check; LOAD_TOKEN dropped from the
  classifier, or CLOSE_SESSION added.

The ROM-RAM side has `t3-rpmb-fixture.c` (171 checks; Sol R1-S2/S3, R2-S3; built by
`build.sh`). It runs the runner's own parser, gate and end verdict on stats lines in the kernel
format:
- a clean run, UNIT ATTENTION retries and HOST_BUSY requeues: PASS;
- each refusal type, guard refusal, read failure, suspend, unavailable counter, refusal-sum
  mismatch, logical mismatch, no read, an unsubmitted OUT/IN and an unvalidated submission:
  FAIL;
- parser edge cases;
- the R1 STOP gate (section 11) on fixture files and a mocked kernel log, covering:
  - the late injection: the shell gate passes, a fatal line arrives, and the launch gate
    refuses;
  - stickiness after the line is gone;
  - a latched, unarmed, missing or garbage kernel latch;
  - the kernel latching between the shell gate and the launch;
  - each fatal line, also as an unterminated last line;
  - near misses and the latch's `armed` line;
  - an unreadable log, dirty counters, and a relay that is not ready;
  - the end verdict with a latch or a sticky STOP.

`t3-rpmb-mutants.sh`: 28/28 caught, including the old `checked == logical` equality and 14
gate mutants (sticky check and record, latched, armed, kmsg scan, unreadable log, relay check,
dropped patterns, a fatal `armed` line, the lost last line, the end verdict ignoring the latch
or the sticky STOP). `t3-r1-gate-shtest.sh`: 38 checks of the real `tee-t3.sh` gate functions
with mocked dmesg and runner, including the late injection. `build.sh` also checks
structurally that `do_client()` runs the gate before `close_extra_fds()` and the client.

Build: W=1 on `crownlte-srpmb-ro.c`, `ufshcd.c`, `scsi_lib.c`, `logging.c`, `main.c`: 0
warnings (fix round 1: `logging.c`, `ufshcd.c`, `crownlte-srpmb-ro.c` again 0; fix round 2:
`main.c`, `logging.c`, `mcp.c`, `client.c`, `admin.c`, `ufshcd.c`, `crownlte-srpmb-ro.c` 0; fix
round 3: `logging.c`, `iwp.c`, `mcp.c`, `main.c` 0; fix round 4: `nq.c`, `iwp.c`, `mcp.c`,
`main.c`, `scheduler.c`, `admin.c`, `client.c` 0). Image rc 0, 0 warnings (incremental on the int14 tree), and a re-make compiles
nothing. Config stable under olddefconfig. checkpatch: 0 errors; the remaining warnings are
long lines, the split format string of `stats` and `sizeof` loops in the host test.

## 5. ROM-RAM vehicle

rom-ram branch `tee-r1` (worktree `/mnt/ssd/tee-r1-romram`) starts at `romram-adb-audio-pid1`
04d7074 (build-41, PID1 Sol R3 approved).
- 3a15079 merges `tee-t3` 68655ca.
- ce205a2 adds stages `r1a`/`r1b` (see `RUN-SHEET.md` "TEE R1").
- 925deac makes the accounting retry-aware and adds the stop gates (Sol R1-S2/S3).
- 1354d4d adds the sticky R1 STOP gate inside every client launch and reads the kernel latch
  (Sol R2-S3).

Rebuilt from this branch, build-41's recipe gives a byte-identical ramdisk (9c899d79).

| ramdisk | flags | sha256 |
|---|---|---|
| build-52 | `TEE_T2=1 TEE_T3=r1a ADB=1 ADB_ROOT=1 DEADLINE=600` | 1ebfb0925173b56dd69e3d9b74241e167731b7eeb0814bbe231c26cca98420ea |
| build-53 | `TEE_T2=1 TEE_T3=r1b ADB=1 ADB_ROOT=1 DEADLINE=600` | e81df087f7e3dcc884a8a6b592022f4c1c5fbd4970bc8facf4eb4f666763f9e7 |
| build-50 / build-51 (superseded) | the same flags before fix round 2 | 3e54fa99... / d8548636... |
| build-48 / build-49 (superseded) | the same flags before the Sol R1 fixes | 6b09b8ec... / 50f44c17... |

`EFS_RO_DIR` cannot be combined with `TEE_T2`; T2 mounts a read-only RAM copy of the whole
EFS. The build-41 extras that need it (`SHUB_S2`, `AUDIO_A5`) are therefore not in the TEE
packs.

Inherited from T2/T3:
- RAM `/data`;
- storage and pass-through nodes hidden;
- the real HALs masked container-wide;
- the daemon at uid 1000 with seccomp and a private user node, preloading only the pinned
  drivers;
- each client at uid 1000 in its own mount and pid namespace with a fresh /proc and exact
  seccomp, no EFS, and no TA command (keymaster `a0` = open/close, gatekeeper `b0` =
  open/close). No key is created.

## 6. Expected run (R1-a), PASS and STOP

Order: R1-a first; R1-b only after R1-a passes. Relevant lines, in order:

1. Kernel at boot: the relay probe line, then `waiting for the UFS RPMB W-LUN`.
2. TEE: `tee r1-stop: armed (samsung,tee-r1-stop): ...`, `SWd log forwarding on`, then Kinibi
   `mtk|` lines.
3. After the UFS release:
   - `RPMB W-LUN 0:0:0:49476 found`;
   - `REQUEST SENSE on the RPMB W-LUN: 0`;
   - `ready: WSM ... hwirq 492 registered`.
4. Runner:
   - `T3 rpmb relay ready after ...`;
   - `T3 rpmb gate irqs=... refused=0 ... guard_refused=0 ...`;
   - `T3 PASS RPMB relay ready, read-only, nothing refused or failed so far`;
   - `T3 PASS R1 gate before pre-flight: kernel latch armed and clear, relay clean, no fatal
     kmsg line`;
   - `T3 PASS pre-flight stage=r1a (..., read-only RPMB relay ready)`.
5. Daemon: `tee session-guard: admin-load-driver ... allowed` ×3, and **no**
   `mcp_cmd: open session: res 32`.
   - The relay logs `#n read addr 0x.... ...: ok` during the loads; 4.9 did about 3 here.
   - Then `T3 daemon ready=1 driver_loads_allowed=3 (want 3) blob_refusals=0` and
     `T3 rpmb after-driver-loads ...`.
6. Before the keymaster client: `T3 R1 gate before the keymaster client: fatal kmsg lines=0` and
   `T3 PASS R1 gate before shell gate: ...`. After its namespace setup, the launch prints
   `T3 PASS R1 gate before client 0 launch: ...`, immediately before the client starts.
7. Keymaster client: `tee session-guard: open-trustlet uuid=ffff..3e type=3 ... allowed`, more
   relay reads (4.9: about 15), then `T3 PASS km stage=a0`.
8. R1-b only: `T3 R1 gate before the gatekeeper client ...`,
   `T3 PASS R1 gate before client 1 launch: ...`, the gatekeeper open-trustlet allowed,
   `T3 PASS gk stage=b0`.
9. End, on the P; stream and in kmsg as `crownlte-romram: T3 rpmb ...`:
   - `T3 rpmb end <stats>`;
   - `T3 rpmb refusals by type: ... total=0 guard=0`;
   - `T3 rpmb commands: logical out=N in=N; validated attempts out=A in=B; submitted out=C in=D
     (retries/requeues out=C-N in=D-N)`;
   - `T3 rpmb no-write evidence: ...`;
   - `T3 R1 fatal kmsg lines=0`;
   - `T3 r1-stop kernel (end): armed=1 latched=0 triggers=0 refused=0 inflight=0 reason=none` and
     `T3 r1-stop kernel: ...`;
   - `T3 PASS rpmb stage=r1a reads_ok=N`;
   - `T3 RESULT stage=r1a PASS`.

**PASS (R1-a):**
- `T3 RESULT stage=r1a PASS`. The runner requires: daemon ready, 3 driver loads, keymaster
  opened, no blob refusal, no EFS write, rpmb end verdict clean, no fatal kmsg line;
- the kernel latch never latched (`r1_stop` `latched=0`) and no gate wrote the sticky STOP;
- the rpmb end verdict (`rpmb_end_problems()`, retry-aware):
  - every refusal counter, `refused`, `guard_refused`, `reads_failed` and `suspended` are 0,
    and no counter is unavailable;
  - `reads_ok` = `served` ≥ 1 (4.9: 15-20 for this sequence);
  - `out_sent` = `served` and `in_sent` = `out_sent`;
  - `guard_out_submitted` ≥ `out_sent` and `guard_in_submitted` ≥ `in_sent`;
  - `guard_out_checked` ≥ `guard_out_submitted` and `guard_in_checked` ≥ `guard_in_submitted`;
- no fatal kmsg line (`R1_FATAL` in `tee-t3-run.c`, the same list in `tee-t3.sh`):
  - the kernel latch's SWd patterns (section 3b);
  - `open session: res 32/`;
  - `diagnostic rejects SCSI opcode a2|b5`;
  - `tee r1-stop: LATCHED|refused|trigger` (the `armed` line is not fatal).

**PASS (R1-b):** the same, plus `T3 PASS gk stage=b0` and both open-trustlet lines allowed.

**What proves no write was issued:**
- `wsm_write` = `wsm_counter` = `frame_*` = 0: the SWd never asked for one.
- `out_sent` = `served`: every logical OUT was a read request the relay classified.
- `guard_refused` = 0, and every submitted OUT (`guard_out_submitted`) went through
  `ufshcd_rpmb_read_command()` in the same queue attempt (`checked` ≥ `submitted`). That
  validation read the payload being DMAed as 0x0004, so every OUT that reached the device was
  a read request.
- The relay has no code that could send anything else (section 3).

**STOP rules** (enforced by the runner and the kernel; Sol R1-S3, R2-S3):
- The R1 STOP gate (`r1_stop_gate()`) runs at the pre-flight, as `rpmb-gate` from `tee-t3.sh`
  before each client, and inside every client launch after its setup, immediately before the
  client starts. It refuses when:
  - the sticky STOP exists;
  - the kernel latch is latched, unarmed or unreadable;
  - the relay is not clean (a refusal, `guard_refused`, `reads_failed`, `suspended`, or an
    unavailable counter);
  - the kernel log has a fatal line or cannot be read.

  The first refusal writes `/dev/crownlte/t3-r1-stop`, and every later gate refuses.
  `tee-t3.sh` also scans kmsg itself before calling it.
- The kernel latch (section 3b) refuses every new open after a trigger. That covers an open
  that starts after the last user-space check.
- R1-b starts the gatekeeper client only if the keymaster client exited 0 with its PASS line
  and the gate is clean. Otherwise:
  `T3 STOP: gatekeeper client NOT started ...; collecting evidence`, then the stage goes
  straight to traces, daemon stop, rpmb end and `RESULT ... FAIL`.
- The operator: on FAIL, keep the logs, do not run R1-b, do not attempt writes, and report
  the logged frame types and addresses.
- `failed: smc` or no `ready` within 60 s: the daemon is not started and the stage fails.
  Report.
- If R1-a still gets res 32 with reads served and nothing refused, the RPMB hypothesis is
  wrong or incomplete. Read the forwarded SWd lines before anything else.

## 7. Artifacts

| item | value |
|---|---|
| kernel commits | 0ce2b435d guard, 7d50b66e2 relay + tests + config, ff4792fbf SWd log, de11c2d1d DTBs, 8979f2eee doc; Sol R1 fixes 8e4a59307 (S1), 464dad793 (S2), c06d32792 doc; fix round 2 8abb7271c (sticky STOP latch, R2-S3), 69b4e36f2 doc; fix round 3 daff841bc (STOP as the last step before every SWd start, R3-S3/S4/S5), 3acfc3471 doc; fix round 4 686893d01 (STOP at NQ admission, R4-S6), 429c784b8 doc; fix round 5 740d615e9 (in-flight count serialised with the publication, R5-S1) (+ this doc update) |
| Image | 90827334ae0b2fc19ac9954d06fc84f6cd745bb1f57e988ab850aa4bfc82cf9e (built at 740d615e9; KO `/mnt/ssd/tee-r1-tools/ko-r1-fix5`, build `/mnt/ssd/tee-r1-out`); superseded 93deead7 (`ko-r1-fix4`), 1c993931 (`ko-r1-fix3`), 205f5b0f (`ko-r1-fix2`), 0f4b6f0c (`ko-r1-fix1`), 6dbe31b8 (`ko-r1`) |
| config | `crownlte-tee-r1.config` 1a870711a6c9e1bf703f43d723470a6e4fa633064da2c59021ae920d77481be4 |
| DTB tee-r1a | ebc0cc22449d85349909a480b856b384dd6fc60b763e2b64212011c93b896228 (+ `samsung,tee-r1-stop`; was 2ff2c884) |
| DTB tee-r1b | fa17ac4f47e687b39796c3275695998c853f2e1428689199451af009978f5db1 (+ `samsung,tee-r1-stop`; was df832ce3) |
| daily DTB (unchanged) | 50db2a14882c156593b3996ea839f8d3f181c01f389acdefb78cfec47ed948a2 (= r6) |
| int14 trial DTB (unchanged) | 17650d5aba5fb1748e853b79775c317fbbd8254c8828e14de8b1afbd2e61fde7 (= r6) |
| pack tee-r1-a | `rom-ram/pack-romram-tee-r1-a` recovery 972c6700ba5cff386e0645be091e521e88d90f4f4131918239cc7fb41530579d (Image 90827334, DTB ebc0cc22, build-52) |
| pack tee-r1-b | `rom-ram/pack-romram-tee-r1-b` recovery 22f06aadeebcdf07c18c5e18342fb51e2e10c1d297161b83816b0b2286cb6bec (Image 90827334, DTB fa17ac4f, build-53) |
| superseded packs | `-s5`: `pack-romram-tee-r1-a-s5` c07fcd2f, `-b-s5` dfb71498 (before fix round 5); `-s4`: `pack-romram-tee-r1-a-s4` 82906f2c, `-b-s4` 448256a4 (before fix round 4); `-s3`: `pack-romram-tee-r1-a-s3` 0acd3286, `-b-s3` b233f482 (before fix round 3); `-s2`: `-a-s2` a43e3143, `-b-s2` eb8853f0 (before fix round 2); `-s1`: `-a-s1` 3161613c, `-b-s1` 63eee4af (before the Sol R1 fixes). Do not run any of them |
| shim / restore | bbea9590, restore RECOVERY 8763860c |

## 8. Open points

1. **Unrun.**
   - The SMC return convention (0 = success) and the hwirq argument (492) are taken from 4.9.
   - The WSM now sits below 4 GiB (default 32-bit coherent mask); 4.9's was at 0x97e280000.
     Both are plain normal-world memory to the SWd. If the SMC fails, this is the first
     suspect.
2. **Registration order.**
   - On 4.9 the WSM was registered at 3.4 s; Kinibi itself starts at TEE probe.
   - Here Kinibi starts at boot, and the WSM is registered only once the delayed UFS host
     exposes the W-LUN, which is still before the daemon (the runner waits for `ready`).
   - If Kinibi needs RPMB before the WSM exists, its own log (now forwarded) should say so.
3. **Counter read refused.** Not one 4.9 boot capture shows GET_WRITE_COUNTER before unlock.
   If the SWd asks for one in R1, the load fails, the refusal is logged (STOP rule), and the
   write-policy stage (b) has to decide.
4. **SWd log content.** It may include TA debug text. It never includes anything the kernel
   adds, but treat the logs as private.
5. **ADB root in the TEE packs** (build-41 parity). An operator with adb root could start TEE
   clients by hand. The relay still cannot write.
6. **Writes (policy b)** are a separate stage with its own review.

## 9. Ledger

| item | state |
|---|---|
| R1 kernel (relay, guard exception, tag, SWd log, sticky STOP latch, DTBs) | built, host-tested; Sol R1 CHANGES fixed; Sol R2 CHANGES (S3) fixed in round 2; Sol R3 CHANGES (S3-S5) fixed in round 3; Sol R4 CHANGES (S6) fixed in round 4; Sol R5 APPROVE, nit S1 fixed in round 5 |
| R1 ramdisks build-52/53 (unchanged in rounds 3 to 5), packs tee-r1-a/-b | built; approved; not run (build-48..51 and the -s1 to -s5 packs are superseded) |
| R1-a hardware run | not started (needs a phone slot) |
| R1-b hardware run | after R1-a PASS |
| writes (policy b) | not started, separate stage |

## 10. Sol review R1 (CHANGES) and fixes

| id | severity | finding | fix | tests |
|---|---|---|---|---|
| S1 | blocker | `logging.c`: the wrap re-read the SWd length after validation of a cached copy; validation checked only `tail < length`. The SWd could raise the length during the wrap and restore it, so a message read went 4 bytes past the 256 KiB allocation | 8e4a59307: `logging_reader.h` `mc_log_drain()`. One snapshot of version/length/head per run; snapshot validated with the tail (`p + 8 <= length <= allocation − header`); wrap with the snapshot only; whole message copied before decoding. The rest of the reader was reviewed: `log_msg()` decoded `ctrl` twice from shared memory and now decodes a copy; `mc_logging_run()` reads head once as a hint | `swd-log-test.sh`: 21,375,915 checks, mutants 13/13 |
| S2 | should | guard counters counted queue attempts (requeues included) but were compared for equality with logical commands | 464dad793: three levels, logical / validated attempts / submissions (section 3). Validation still runs on every attempt. rom-ram 925deac: retry-aware end verdict | `t3-rpmb-fixture` 119 checks, mutants 14/14 |
| S3 | should | R1-b launched the gatekeeper client after a failed keymaster client; the pre-flight did not check `reads_failed` | rom-ram 925deac: the gate (refusals, guard refusals, read failures, suspend, unavailable counters) at pre-flight, before and inside every client launch, plus a fatal kmsg scan; gatekeeper only after keymaster status 0 + PASS + clean gate; any fatal line fails the stage | `t3-rpmb-fixture` (gate cases), `tee-t3.sh` syntax check; no hardware |

## 11. Sol review R2 (CHANGES) and fix round 2

S1 and S2 are resolved. Sol re-confirmed the read-only property, including the bsg/SG_IO paths:
no OUT other than 0x0004 can be sent.

| id | severity | finding | fix | tests |
|---|---|---|---|---|
| S3 | should | `tee-t3.sh` sampled kmsg before the counter gate, and the inner launch gate never checked kmsg. A late fatal line (for example `check magic fail`) left the counters clean and let gatekeeper start (Sol reproduced gate_rc=0, fatal_after_gate=1) | kernel 8abb7271c: sticky STOP latch at the TEE-open boundary (section 3b; DT-armed in the R1 DTBs only, every other DTB byte-identical). rom-ram 1354d4d: `r1_stop_gate()` (sticky file, kernel latch armed and clear, relay clean, kmsg scan) at the pre-flight, as `rpmb-gate`, and inside every client launch after setup, immediately before the client; the end verdict fails on a latch or a sticky STOP | kernel `r1-stop-test.sh` 1,514 checks, mutants 11/11; rom-ram `t3-rpmb-fixture` 171 checks (late injection, stickiness, latch states), mutants 28/28, `t3-r1-gate-shtest.sh` 38 checks, structural `do_client` order check |

Fix round 3 (section 12) narrows the residual window stated here.

## 12. Sol review R3 (CHANGES) and fix round 3

Confirmed: the read-only property, the latch locking, the cleanup and the DTB isolation.
Kernel only; the ramdisk is unchanged (build-52/53 are kept and only repacked with the new
Image).

| id | severity | finding | fix (daff841bc) | tests |
|---|---|---|---|---|
| S3 | should | `log_eol()` matched a fatal SWd line before `dev_info()` but latched after printing. Console output or preemption could delay the latch while another CPU passed every open check, and a split pattern cannot be recovered from kmsg | latch right after a successful scan, before the line is printed | `r1-boundary-test.sh` S3: latched at the print, whole line and every split position |
| S4 | should | the GP open checked STOP only at its start; `iwp_open_session()` → `iwp_cmd(SID_OPEN_TA)` → `nq_session_notify()` had no later check, so a delayed GP open could enter the SWd after STOP | STOP check for SID_OPEN_TA as the last step of `iwp_cmd()` before the notification; the existing unwind is unchanged. Audit of every SWd path (section 3b): only MCP OPEN_SESSION, CHECK_LOAD_TA, LOAD_TOKEN and IWP SID_OPEN_TA start or load something new, and each is checked last | S4: delayed GP open refused before notify, cleanup checked; other IWP commands pass |
| S5 | nit | the MCP check ran before the `queue_lock` wait, which can last a whole MCP transaction | re-check after `queue_lock` is held, before the copy or the notification, through the normal error exit | S5: latch during the lock wait refuses all three guarded commands, buffer untouched, no notify, locks released, log FAILED/EPERM |

The residual stated here in round 3 was too narrow. Sol review R4-S6 showed that
`nq_session_notify()` takes the sleeping `notifications_mutex` after these checks. Section 13
gives the final residual.

## 13. Sol review R4 (CHANGES) and fix round 4

R3 S3 and S5 are resolved. The SWd route audit was confirmed independently (no other route),
and the cleanup on all new refusal exits, the read-only property and the DTB isolation are
intact. Kernel only; the ramdisks build-52/53 are kept and repacked.

| id | severity | finding | fix (686893d01) | tests |
|---|---|---|---|---|
| S6 | should | the final MCP/IWP checks came before `nq_session_notify()`'s sleeping `notifications_mutex`; an open could pass them, block, and publish after STOP latched; overflow notifications could wait for a later flush | the start/load flag is carried into NQ submission (`nq_session_notify_r1()`). Under `notifications_mutex`, the STOP check and the admission (ring push or overflow add) run under the latch spinlock that every trigger takes. A refusal returns -EPERM through the callers' existing cleanup. Overflow policy: admitted = in flight, delivered by the next flush, counted and logged | `r1-boundary-test.sh` now compiles the real NQ path with STOP injected in the real `notifications_mutex` wait (509 checks, 17/17 mutants); `r1-stop-test.sh` in-flight accounting (1,518 checks, 12/12) |

**Final residual.** For a start/load notification there is no time window between the last
STOP check and its admission: the two run under the latch lock, so every such notification
is refused or admitted strictly before the latch. What remains is by definition:
- a notification admitted before the latch is in flight;
- if it sits in the NQ overflow list, the next flush delivers it after the latch. That is
  counted in `r1_stop` `inflight=` and logged as `tee r1-stop: in-flight start notification
  ...`;
- the R1 runner fails the stage whenever the latch is set, whatever the in-flight count.

Commands to already open sessions (invoke, close, cancel, notify) and non-start MCP commands
are not refused (section 3b).

## 14. Sol review R5 (APPROVE) and fix round 5

Approved: R4 S6, R2 S3 and R3 S4 resolved, no lock inversion, the harness uses the production
NQ/MCP functions, no daily-build regression.

| id | severity | finding | fix (740d615e9) | tests |
|---|---|---|---|---|
| S1 | nit | `inflight=` could undercount: `mc_r1_stop_inflight()` released the latch lock before `notif_queue_push()`, so a latch in between let an overflow start entry be published after STOP uncounted | `mc_r1_stop_publish_begin/end()`: latch observation, ring push and count in one latch-lock section, logged after the unlock | `r1-boundary-test.sh` 517 checks: trigger injected inside the real `notif_queue_push()`; mutants 18/18 |

The final residual is the one in section 13. Every in-flight start publication that happens
after the latch is now counted exactly.
