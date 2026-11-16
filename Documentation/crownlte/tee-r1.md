# TEE R1: read-only RPMB relay and SWd log (crownlte-tee-r1)

Status: build-only, 2026-11-16. Nothing here has run on the phone. A Sol review is pending.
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
| guard counters | `struct ufs_hba` `crownlte_rpmb_{out_ok,in_ok,refused}` | 0 |
| SWd log forwarding | `MobiCoreDriver/main.c` DT `samsung,tee-swd-log` → `mc_logging_enable()`; bounded reader in `logging.c` | off (as 4.9) |
| R1 trial DTBs | `exynos9810-crownlte-tee-r1.dtsi`, `romram-v23a-int14-tee-r1a.dts`, `-tee-r1b.dts` | only these two DTBs |
| config | `arch/arm64/configs/crownlte-tee-r1.config` = `crownlte-int14.config` + `CONFIG_SCSI_UFS_CROWNLTE_SRPMB_RO=y` | |

**No other DTB changes.** The daily DTB `exynos9810-crownlte-int14.dtb` and the int14
trial, -rtc, -nfcbl, -deep and -rtc-deep DTBs compile byte-identical to r6
(`/mnt/ssd/int14-tools/dtb-r6`). Without the node the relay never probes, sends no SMC and
requests no IRQ. Its only effect is the guard exception, which passes nothing without the
relay's tag.

The R1 DTBs differ from `romram-v23a-int14` in four places (decompiled diff):
- `model`;
- `/tee`: okay, SPI 233 rising, self-test report at 110 s, session guard, the FSD2 and
  DebugSession allow list, the pins, `samsung,tee-swd-log`;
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
guard_out_ok= guard_in_ok= guard_refused=
```

TEE driver: `SWd log forwarding on (samsung,tee-swd-log)`, then SWd lines as `mtk|...` (Kinibi
kernel) and `<source>|...` (TAs and drivers).
- The forwarded lines are SWd-controlled text. Treat trial logs as private, as with the other
  packs.
- The reader stops (`Bad log header ...`) if the SWd's head or length leaves the shared
  buffer, or if the length changes while the reader runs.
- Each worker run reads at most one buffer's worth of messages.

## 4. Tests

`tools/testing/crownlte/srpmb-ro-test.sh` (host, ASan/UBSan) uses both policy headers verbatim.
**5,021,081 checks, 0 FAIL; mutants 29/29 caught.**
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

Build: W=1 on `crownlte-srpmb-ro.c`, `ufshcd.c`, `scsi_lib.c`, `logging.c`, `main.c`: 0
warnings. Image rc 0, 0 warnings (incremental on the int14 tree), and a re-make compiles
nothing. Config stable under olddefconfig. checkpatch: 0 errors; the remaining warnings are
long lines, the split format string of `stats` and `sizeof` loops in the host test.

## 5. ROM-RAM vehicle

rom-ram branch `tee-r1` (worktree `/mnt/ssd/tee-r1-romram`) starts at `romram-adb-audio-pid1`
04d7074 (build-41, PID1 Sol R3 approved).
- 3a15079 merges `tee-t3` 68655ca.
- ce205a2 adds stages `r1a`/`r1b` (see `RUN-SHEET.md` "TEE R1").

Rebuilt from this branch, build-41's recipe gives a byte-identical ramdisk (9c899d79).

| ramdisk | flags | sha256 |
|---|---|---|
| build-48 | `TEE_T2=1 TEE_T3=r1a ADB=1 ADB_ROOT=1 DEADLINE=600` | 6b09b8ec80cefe18c5e3e0e399e427ff5d6d1ac8a3c4502b64bc6fb199ca93bb |
| build-49 | `TEE_T2=1 TEE_T3=r1b ADB=1 ADB_ROOT=1 DEADLINE=600` | 50f44c170ff1043ea0059ff282fa606a97e25eae7ce5bb5fd57262847a5f20d0 |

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
2. TEE: `SWd log forwarding on`, then Kinibi `mtk|` lines.
3. After the UFS release:
   - `RPMB W-LUN 0:0:0:49476 found`;
   - `REQUEST SENSE on the RPMB W-LUN: 0`;
   - `ready: WSM ... hwirq 492 registered`.
4. Runner:
   - `T3 rpmb relay ready after ...`;
   - `T3 rpmb pre-flight irqs=... refused=0 ... guard_refused=0`;
   - `T3 PASS RPMB relay ready, read-only, no refusals so far`;
   - `T3 PASS pre-flight stage=r1a (..., read-only RPMB relay ready)`.
5. Daemon: `tee session-guard: admin-load-driver ... allowed` ×3, and **no**
   `mcp_cmd: open session: res 32`.
   - The relay logs `#n read addr 0x.... ...: ok` during the loads; 4.9 did about 3 here.
   - Then `T3 daemon ready=1 driver_loads_allowed=3 (want 3) blob_refusals=0`.
6. Keymaster client: `tee session-guard: open-trustlet uuid=ffff..3e type=3 ... allowed`, more
   relay reads (4.9: about 15), then `T3 PASS km stage=a0`.
7. End, on the P; stream and in kmsg as `crownlte-romram: T3 rpmb ...`:
   - `T3 rpmb end ...`;
   - `T3 rpmb refusals by type: ... total=0`;
   - `T3 rpmb no-write evidence: every one of N SECURITY PROTOCOL OUT was a classified 0x0004
     read request (out_sent=served=guard_out_ok), relay refusals=0, guard refusals=0`;
   - `T3 PASS rpmb stage=r1a reads_ok=N`;
   - `T3 RESULT stage=r1a PASS`.

**PASS (R1-a):**
- `T3 RESULT stage=r1a PASS`: daemon ready, 3 driver loads, keymaster opened, no blob
  refusal, no EFS write, rpmb PASS;
- no `res 32` in kmsg;
- `reads_ok` ≥ 1 (4.9: 15-20 for this sequence) and `reads_failed` = 0;
- all refusal counters 0 and `guard_refused` = 0;
- `out_sent` = `served` = `guard_out_ok` and `in_sent` = `guard_in_ok`;
- no `diagnostic rejects SCSI opcode b5` or `a2`.

**PASS (R1-b):** the same, plus `T3 PASS gk stage=b0` and both open-trustlet lines allowed.

**What proves no write was issued:**
- `wsm_write` = `wsm_counter` = `frame_*` = 0: the SWd never asked for one.
- `out_sent` = `served`: every OUT the relay issued was a read request it classified.
- `guard_out_ok` = `out_sent` and `guard_refused` = 0: the guard saw only those OUTs, each with
  a 0x0004 payload, and nothing else.
- The relay has no code that could send anything else (section 3).

**STOP rules:**
- Any refusal (relay or guard), `reads_failed` > 0, `res 32`, or a SWd line about RPMB magic or
  partition init: stop, keep the logs, do not run R1-b and do not attempt writes. Report the
  logged frame types and addresses.
- `failed: smc` or no `ready` within 60 s: the daemon is not started (runner) and the stage
  fails. Report.
- If R1-a still gets res 32 with reads served and nothing refused, the RPMB hypothesis is
  wrong or incomplete. Read the forwarded SWd lines before anything else.

## 7. Artifacts

| item | value |
|---|---|
| kernel commits | 0ce2b435d guard, 7d50b66e2 relay + tests + config, ff4792fbf SWd log, de11c2d1d DTBs (+ this doc) |
| Image | 6dbe31b805e901312707f30f07c4f43abdd0db9292014c0c4ef835dfbc2d7615 (KO `/mnt/ssd/tee-r1-tools/ko-r1`, build `/mnt/ssd/tee-r1-out`) |
| config | `crownlte-tee-r1.config` 1a870711a6c9e1bf703f43d723470a6e4fa633064da2c59021ae920d77481be4 |
| DTB tee-r1a | 2ff2c8849b779647ba34f943444dc5a9324329be3ebd35e82375974ced2b8a9b |
| DTB tee-r1b | df832ce316194452828f9f73b32f480ae82f2593a0b8b6b8b95e08ea39d03808 |
| daily DTB (unchanged) | 50db2a14882c156593b3996ea839f8d3f181c01f389acdefb78cfec47ed948a2 (= r6) |
| int14 trial DTB (unchanged) | 17650d5aba5fb1748e853b79775c317fbbd8254c8828e14de8b1afbd2e61fde7 (= r6) |
| pack tee-r1-a | `rom-ram/pack-romram-tee-r1-a` recovery 3161613c1475bb6c25d815983c2079a85a604a0e656776beeff53dfff52e11d2 |
| pack tee-r1-b | `rom-ram/pack-romram-tee-r1-b` recovery 63eee4afe1ad5e92048c7850454a0b8d2d68838f233005fbf851a49b5940f12e |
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
| R1 kernel (relay, guard exception, tag, SWd log, DTBs) | built, host-tested; Sol review pending |
| R1 ramdisks build-48/49, packs tee-r1-a/-b | built; Sol review pending; not run |
| R1-a hardware run | not started (needs a phone slot) |
| R1-b hardware run | after R1-a PASS |
| writes (policy b) | not started, separate stage |
