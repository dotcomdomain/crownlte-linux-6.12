# crownlte modem-1: the 4.9 modem_v1 driver on 6.12, stages M0 and M1

Branch `crownlte-modem-1` from int16 `74a0e0cbd`, worktree `/mnt/ssd/modem1` on gekko. On the
phone (2026-11-19): the round-2 M0 pack (FAIL, safe; fix round 5), the round-5 M0 pack (PASS
except one vehicle finding; fix round 6), the round-6 M0 pack (warm PASS, framework finding F1;
fix round 7), the round-7 M0 pack (warm PASS, F1 again just before the teardown; fix round 8)
and the round-8 M0 pack (warm PASS, NV guard valid: **the M1 qualifier**; round 9 changed only the
verdict rules, section "M0 r8 hardware run and round 9"; round 10 simplified the M1 verdict, section
"Round 10"; round 11 fixed the M1 procedure and made the RUN-SHEET checklist the only M1 PASS list,
section "Round 11"; round 12: the agent runs M1 and the owner watches the phone, section
"Round 12"; round 13: the RECOVERY handoff fenced and run-trial.sh tested, section "Round 13";
round 14: phone-side journaled RECOVERY writes, section "Round 14"; round 15: journaled dispatches
under a phone-side lock and no same-boot override of a pending reboot, section "Round 15"; round 16:
a capture supervisor and the expected image digest in run-trial.sh, section "Round 16"; round 17:
one device-side authority over RECOVERY writes and reboots, a strict journal, section "Round 17";
round 17b: a fenced verification, signals after the reboot request, a reboot command that may
have queued the reboot, the capture's Windows process tree, liveness and the durability facts,
section "Round 17b"; round 18: a kernel lock and an exact journal on the phone, one owner and one
final verdict on the PC, and the capture in a Windows job object, section "Round 18"; round 18b:
durable journal appends, the lock file's identity, a pipe-held owner lock, one verdict and
Lineage's recovery updater, section "Round 18b"; round 18c: an init that never replaces a
journal, a restart command that must run, O_DIRECT read-backs, an owner token, one verdict on every
path, section "Round 18c"; sleep trials and M1 on hold until the rehearsal). M1 has
not run. The design is `roadmap/modem-design.md` (sha `1757f98f`, cited as
DESIGN), the 4.9 reference kernel is `/root/crownlte-hid-kernel` (K49), and the 4.9 boot log is
LOG49 = PC `C:\Users\Patrick\Downloads\Codex Projects\kernel-upgrade\research\diagnostic-capture\trial-kmsg-20261015\first-return\2-last_kmsg.bin`
(a NUL-padded kmsg dump; LOG49 line numbers are those of `tr -d '\000'` output).

Owner decisions applied (2026-11-17): D1 G-CP armed only in a separate M1 trial DTB; D2 the CP
firmware is the phone's own RADIO, copied into RAM at trial time; D3/D4 EFS is a read-only RAM copy
of the whole partition in M0-M1; D5 `IOCTL_MODEM_CP_UPLOAD` only logs, debug level stays LOW; D9 no
voice/ABOX work; D10 no KLAT and no CP RAM logging; D11 SIM slot 1.

**No daily DTB changes.** No daily DTB has a modem node, so the daily kernel never probes the
driver: `exynos9810-crownlte-int14` and every int16 trial DTB rebuild byte-identical.

**Fix round 1 (Sol R1 = CHANGES, 2026-11-17).** Sol confirmed M0 safe, the vehicle unable to write
EFS back, and the boot map/unmap order and SMC forms equal to 4.9. Fixed:
- S1: no CP or userspace bytes in kmsg (section 4, test P1).
- S2: a failed mailbox arm leaves everything disarmed.
- S3: probe failures unwind the CP interrupts and the mailbox callbacks.
- S4: a failed CP status read or init ends the boot (section 3).
- S5: `modem-check.sh` enforces the RUN-SHEET values (section 9).
- Section 3 now states exactly what M0 maps.
- Section 10.1 answers Sol's NV/EROFS question; the answer added the vehicle's NV guard.
The round-0 packs are kept as `modem-m0-s1`/`modem-m1-s1` with `SUPERSEDED.txt`.

**Fix round 2 (Sol R2 = CHANGES, 2026-11-17).** Sol: R1 S2-S5 resolved; S1 still open; M1 not
approved for hardware, because persistent EFS protection is sound but RF-calibration safety was not
established. Fixed:
- S1: task names are no longer logged (TGID instead), and the checker refuses any userspace-chosen
  name.
- S6: before RADIO exists, M1 requires an exact match of the whole `nv_data.bin` with a reference
  taken on the running 4.9 phone (section 10.1). rild's checksum is kept only as a compatibility
  check.
- The DSDS RIL instance was compared function by function (10.1).
- S7: a blind logcat or kmsg capture FAILs.
- S8: a failed CP stop is reported and leaves the CP "possibly powered".
- S9: a confirmed stop clears the running state.
- The docs and RUN-SHEET say that the NV watch is detection only, and that the reference match is
  the barrier.
- Round-1 packs: `modem-m0-s2`/`modem-m1-s2`, superseded.

**Fix round 3 (Sol R3 = CHANGES, 2026-11-17).** Sol: R2 S1, S7, S8 and S9 resolved; S6 resolved in
substance; the transmission-before-radio-power question does not block an attended M1; M1 will be
approved once S10 is fixed.

S10: the wrapper could report success while RECOVERY still held the armed M1 image and its
reference. The owner fixed `run-trial.sh`: an EXIT trap restores RECOVERY with 3 verified attempts
and exits 3 with `RECOVERY STILL ARMED`. The wrapper side:
- `modem-m1-run.sh` treats RECOVERY as armed from the start of `run-trial.sh` and propagates its
  exit status.
- On every exit path (traps on EXIT, INT and TERM; TERM is forwarded to `run-trial.sh`) it
  deletes the patched copy and re-verifies RECOVERY = `8763860c…` itself over adb on 4.9.
- If RECOVERY is not that image, it restores it from the phone's checked `bright-recovery.img`,
  up to 3 times.
- Its last line is `RESULT: rc=<n>; RECOVERY not armed | MAY STILL BE ARMED`.
- `modem-m1-run-test.sh` tests it against a mocked phone and mocked `run-trial.sh`.
- The RUN-SHEET gives the manual restore.
- The packs are unchanged; only the wrapper changed.

**Fix round 4 (Sol R4 = CHANGES, 2026-11-17).** Sol: R3 S10 resolved for the path after arming;
the owner's `run-trial.sh` change has no issues. M1 is approved once S11 is fixed, and runs only
with the owner present, after an M0 PASS that includes the NV guard `passes` line.

S11: a preflight refusal printed `RECOVERY not armed`, because ARMED started at 0, even when
RECOVERY was found not normal (an earlier, interrupted M1 could have left its image). The fix
tracks VERIFIED separately from ARMED:
- VERIFIED is set only when this invocation reads RECOVERY = `8763860c…`, and cleared when a
  trial starts.
- The RESULT line says `RECOVERY not armed (verified normal in this run)` only then, and
  `RECOVERY MAY STILL BE ARMED` otherwise (`(not verified in this run ...)` for refusals and
  interruptions before the check).
- The preflight refusal still writes nothing.
- Tests: the final line is asserted on every refusal and on interruptions before arming. Mutants
  restore the R3 behaviour and related shortcuts.

**M0 hardware run and fix round 5 (2026-11-19).** The round-2 pack `modem-m0` (`c9fd2d0b`) ran
unattended. It failed safely: nothing was powered or written, and the phone returned to 4.9.
- **Blocker:** at 0.248 s, `shm_ipc shmem@f6e00000: CP memory map verification: FAIL!`, then
  `probe with driver shm_ipc failed with error -22` and `mif: modem_probe: waiting for
  mcu_ipc/shm_ipc` for the rest of the run, so the whole modem stack never probed.
  - The MEM table was present (a warm reboot from 4.9 leaves it in the first CP memory page).
  - The round-0 port had added "every bin inside `modem_if` (0x09200000)" to 4.9's check. The LOG
    bin (0x09200000 + 0x02000000) lies in the separate CP RAM logging reservation right after
    `modem_if`, as on 4.9 (`modem_if_reserved_cplog_setup`: 0xF9200000, 32 MiB). 4.9 verifies the
    same table (its sec_log on this phone, same boot sequence: `PASS!`).
- **Minor:** `efs-ro: list line 2 rejected errno=74 (check)`. Line 2 is the root entry `D . radio
  system 0771`, which describes the EFS_RO builds' tmpfs root. The phone's EFS root is set by the
  vendor rc at every boot: `chown radio system` + 0771 at fs (init.samsungexynos9810.rc:814-815),
  then `chown system radio /efs` + 0771 at post-fs-data (init.samsung.rc:94-95). Both commands
  appear, failing with EROFS, in the M0 kmsg. So the root is system:radio, and the owner compare
  failed (EBADMSG).
- Seen as expected: `modem: NV guard (M0, log only): nv_data.bin passes rild's NV check (valid)`.

Fixed (section 4 "CP memory map", section 8 vehicle):
- `shm_ipc_map.h` (plain C, host-tested) checks the table:
  - the bin count and contiguity as 4.9, unchanged;
  - IPC, VSS, VPA, ZMC: wholly inside the no-map `modem_if`;
  - LOG: wholly inside the `cp_ram_logging` reservation, which must exist and be no-map. It is found
    from DT by its 4.9 compatible `exynos,cp_ram_logging` (new on the existing no-map node
    `cp-ram-logging@f9200000` in `modem.dtsi`) and never mapped (D10);
  - other tags (4.9 ignores them, so does the port): wholly inside one of the two no-map
    reservations, else the table is refused;
  - a failure names the bin, its kind and the check; the tag itself is never printed.
- `modem_if` must be no-map, and the derived VSS parameter window joins the window check.
- The cold-boot path (no MEM table, DT sizes) is unchanged.
- Vehicle: the MODEM builds compare only the type and mode of the EFS copy's root; every other
  entry as before. This code is under `RR_MODEM`, so build-41 still rebuilds byte-identical.
- The SMC argument with the MEM table was re-checked against 4.9: mode 0 gets `mode | phys_base` =
  `0xF0000000` (`link_device_shmem.c`, as K49 `link_device_shmem.c:2293-2294`). The logged
  `mode=0, ...` line prints the mode before the OR, as 4.9 did.
- **Observed variant (open question 1, answered):** this phone, warm reboot from 4.9, has
  `use_cp_memory_map=1` with MEM0, 5 bins: VSS 0x07900000+0x00700000, IPC 0x08000000+0x00500000,
  ZMC 0x08500000+0x00B00000, VPA 0x09000000+0x00200000, LOG 0x09200000+0x02000000; dram_size
  0x07900000, ext_mem_size 0x01900000. All derived sizes equal the DT ones, and the M0 PASS rule
  (section 9 #2) now requires these exact values.
- New packs `modem-m0-r5` and `modem-m1-r5` (section 8); `modem-m0`/`modem-m1` superseded. (At the
  time M1 needed an M0 PASS with `modem-m0-r5`; superseded: the qualification is now a warm
  `modem-m0-r8` PASS, round 8, S19.)

**Round 18c: an init that never replaces a journal, a restart command that must run, O_DIRECT
read-backs, a lock record by inode, an owner token, one verdict on every path, a transport that
never outlives its caller (Sol R14-D on the device side and R14-P on the PC side of round 18b:
CHANGES; 2026-11-21; for Sol review).** Every reproduced item got a test schedule first; the new
cases fail on the round-18b scripts. Per-finding map: `r18c/review/CHANGES-r18c.md` (line numbers
of the neutral copies).
  - **Read-only phone checks (2026-11-21, phone asleep on USB, no call).** S1: toybox 0.8.12 `dd`
    has `iflag=direct`; an O_DIRECT read of RECOVERY (`/dev/block/sda11`, 68149248 bytes,
    4096-byte sectors) gives the same hash as a cached read (`8763860c…`, the normal image). S2:
    `/data` is f2fs on `/dev/block/sda25`, device 259:9; major 259 is `blkext` (minors handed out
    at boot in probe order), so st_dev may change across boots or kernels. B3: toybox `sync` takes
    no file and `fsync` is the only checked per-file call (already used); the kernel is 4.9, whose
    `syncfs` reports no writeback error.
  - **Device.** init checks that fd 9 is still the file at the lock path, creates the journal and
    then the marker exclusively (noclobber, O_EXCL) and checks the lock's identity again before
    `ok`: a delayed init refuses, never replaces (B1). A reboot op is refused before `start`
    (`failed ... no-reboot-cmd`) unless its restart command is present and executable; after the
    request, `issued` is logged only when the command did not fail to execute (exit 126/127 within
    2 s: `rejected ... reboot-cmd-exec`), and the PC reports that at once as indeterminate; only a
    confirmed new boot ever counts as the reboot (B2). Every read-back of the slot reads it with
    O_DIRECT (S1). The marker is compared by inode; the live fd-vs-path check keeps the device
    (S2). B3 is documented, not changed: no userspace call proves durability on f2fs
    `fsync_mode=nobarrier`; correctness rests on the boot replay (an open write dispatch of an
    earlier boot is unresolved) and the PC's final fenced hash.
  - **PC.** The keeper writes a fresh random token into the lock record once it holds the lock;
    `rtj_owner_ok` needs the lock held and our token in the record; a probe error is not
    ownership (PB1). A signal while the owner lock is taken is deferred and handled right after
    it, and once the verdict is decided HUP/INT/TERM are ignored: exactly one verdict, and a final
    exit status (PB2, in run-trial.sh, modem-m1-run.sh and restore-after-hang.sh). The transport's
    TERM, grace (2 s) and KILL fit inside the deadline, and every exit ends and reaps the call in
    flight (PS1). adb, attrib and the launcher run without the keeper pipe (PS2). The supervisor
    stops a launcher that never reported through the Windows pid read at its spawn, and refuses a
    taskkill when that pid is unreadable or differs from the report (PS3). The wrapper counts held
    signals (a second escalates) (PS4). The restorer checks the recovery updater before any push,
    in every mode (PS5). The P4 timing test counts from the signals (PS6).
  - **Review copies.** `make-review-copy.sh --neutral` also replaces RECOVERY, recovery, reboot,
    flash and phone by SLOTB, slotb, restart, write and unit in every file (CHANGES and tests
    too), keeping every line where it is; the neutral set passes the suite on gekko.

**Round 18b: durable journal appends, an exact read-back, the lock file's identity, a keeper held by
a pipe, one verdict, and Lineage's recovery updater (Sol R13-D on the device side and R13-P on the
PC side of round 18: CHANGES; 2026-11-21; for Sol review).** Every reproduced item got a test
schedule first; the new cases fail on the round-18 scripts. The design is kept, with two
additions said here: the marker records the lock file's identity (D4), and the PC owner lock's
keeper is held by a pipe instead of registered pids (P1/P6). Per-finding map:
`r18b/review/CHANGES-r18b.md`.
  - **Device (D1-D8).** Every journal append is fsynced per file (toybox 0.8.12 `fsync`), then
    `sync`, then read back byte for byte, newline included (D1, D2): `dispatch` and `start` are
    durable before `dd`. The slot write is `dd conv=fsync`, and `blockdev --flushbufs` drops the
    cache before the read-back and before every verification. A write dispatch of an earlier
    boot without an end is closed as `unresolved` (boot-changed) once a newer boot is known, never
    `clear`: its worker finds no open dispatch, and `restore-after-hang.sh` resolves the slot. A
    reboot dispatch of an earlier boot can only fail `stale-boot` (D7). After `requested` and the
    restart command's start the worker writes `issued`; the PC counts a reboot as under way only
    with it, and a `boot unreadable` reply is no answer (D3). `--init-journal` records the lock
    file's device:inode in the marker; every lock taken checks its fd against the path and the
    record, so a renamed or replaced lock file is refused by everyone until the damaged-journal
    repair (D4). A dispatch not started at the op deadline is withdrawn under the phone's lock;
    a rejection counts only once its withdrawal succeeded (D5); `unresolved` ends a dispatch poll
    at once (D6); `pipefail`, the snapshot's checks without pipelines, and `fail`/`unres` check
    their own appends (D8). The marker must be a regular file.
  - **PC (P1, P3-P10).** The owner lock's keeper reads a pipe whose only write end is the owner's
    fd 7, inherited by everything the owner starts: the lock lives exactly as long as any of them
    (no handover window, no pids), and every dispatch rechecks it (P1, P6). Replies count only
    with their exit status (P3). The reboot poll's transport query is backgrounded, a second
    signal stops `run-trial.sh` at once anywhere in the run, and the wrapper forwards every signal
    as TERM (P4). Every adb call is capped by the deadline and ended by escalations and exits (P5).
    The launcher reports its pid before Add-Type and the supervisor reads the report to the end,
    taskkill only while its own launcher process is unreaped (P7; launcher `5b9b0ca8…`). One
    verdict per run: an inner `run-trial.sh` prints `check before handing back: ...`, and the EXIT
    trap is in place before the owner lock (P8). Exit 3 only when the final verdict does not
    verify RECOVERY (P9). The review copies run as a set (P10).
  - **P2 (out of scope by design).** A RECOVERY writer outside every lock is not fenced. Every
    verdict holds "as of the fence": it certifies RECOVERY against writers that go through
    `rt-op.sh`, the only writer this harness has. Lineage's own updater is such a writer: on this
    phone `/vendor/etc/init/vendor_flash_recovery.rc` starts `install-recovery.sh` (it applies
    `/vendor/etc/recovery.img` to RECOVERY) when `persist.vendor.recovery_update=true`. The tools
    read the property first and refuse unless it is empty, `false` or `0` (read on 2026-11-21:
    not set). Sleep trials and M1 remain on hold until the rehearsal has run again.

**Round 18: a kernel lock, an exact journal, one owner, one final verdict, and the capture in a
Windows job object (Sol R12d on the device side and R12-P on the PC side of 17b: CHANGES;
2026-11-20; for Sol review).** Sol reproduced every item in its mocks: S81-S91 (device) and
S101-S110 (PC). The owner chose to simplify again. Only PC tools, the phone-side `rt-op.sh` and the
run sheets changed: no kernel or ramdisk rebuild, no repack; the r8 packs and the `modem-m0-r8`
qualification are unchanged. Sleep trials and M1 stay on hold until the rehearsal has run again
with the round-18 changes (`REHEARSAL-r17.md`, its round-18 list).
- **Device side (rom-ram `f815f90`).**
  - **A kernel lock (S83, S86, S89).** Every participant takes `flock -x` on fd 9 of
    `/data/local/tmp/rt-lock` (a regular file; a directory or a symlink there is refused), retried
    for 10 s. The lock lives as long as any process holds that fd, so a killed `rt-op.sh` whose
    `dd`, `sync` or `reboot` still runs keeps it, and nothing can break it. The symlink lock,
    `.brk`, the release step and the pid checks are gone. On the phone, toybox 0.8.12 `flock` and
    mksh were measured on 2026-11-20 (scratch dir only): mksh closes `exec 9>>` descriptors on exec,
    so every subcommand runs as `c_<sub> 9>>"$LF"`. The PC retries an admin call (dispatch,
    abandon, withdraw, confirm, verify) that found the lock busy for up to 200 s, longer than the
    reboot op's 120 s hold.
  - **One journal writer (S84).** Only the lock holder appends, and every append is read back as
    the journal's exact last line (`tail -n 1`) after `sync`. A refused worker writes to the
    non-authoritative `/data/local/tmp/rt-diag.log`, never the journal.
  - **Init under the lock (S81, S87).** `init` refuses while the journal or its marker exists; a
    lone marker or a lone journal is damaged (run sheet: the manual repair).
  - **A write stays unresolved until proven (S82).** After `start`, any end but `done` (dd, sync
    or read-back failed, an abandoned op) leaves the slot `unresolved`: a flash or a trial reboot is
    refused on it, and only a `done` restore or a fenced `verify <boot> 8763860c… <id>` that reads
    the original (journaled `verified`) resolves it. A restore checks its source before it
    cancels anything; the cancellations are recorded in its one `start` line (S90).
  - **An exact validator (S85).** The journal is copied with a checked `cat`; NUL bytes, a missing
    final newline and every transition outside the grammar are damage (init first and unique,
    positive pids, canonical boot ids, no `done` after a newer boot, cancellations only of older
    same-boot dispatches).
  - **Pinned digests (S88).** A restore writes only the original image; `start` carries the
    digest; the `sync` status is checked; hashes are parsed whole (no `| cut`).
  - **Liveness (S89).** A refused worker is launched again (twice) or its dispatch is withdrawn
    under the lock (`withdrawn`, it can never run). The PC's readiness rules equal the device's
    admission.
  - **The boot id is read after the lock (S91).**
- **PC side (rom-ram `f815f90`, `5f28c1d`; run sheets `61b1205`).**
  - **One owner per phone (A, S101).** The outermost tool (`modem-m1-run.sh`, `run-trial.sh` or
    `restore-after-hang.sh`) takes an exclusive `flock` on
    `C:\Users\Patrick\tools\.rt-owner-<SERIAL>.lock` before it touches the phone, and
    holds it until its final verdict is printed. On Git Bash (Cygwin) a `flock(2)` left on an
    inherited descriptor was lost once another process locked that descriptor and exited (measured
    on this PC; on Linux it stays with the descriptor), so the lock is held by a keeper: a small
    perl process that takes it, is never locked through by anything else, and lives as long as any
    registered owner process (the outermost tool and the children that inherited the
    ownership), ignoring terminal signals; a new owner tries for 3 s, so that the keeper of an
    owner that has just ended has let go. `run-trial.sh` inherits the ownership from the wrapper
    only with the owner's token (`RT_OWNER_TOKEN`), while the lock is held, and when its parent is
    a registered owner; any other tool refuses and touches nothing. `restore-after-hang.sh`'s
    process scan is gone.
  - **One final verdict (C, S101, S108, S109).** `rtj_verdict` runs at the end of every entry point
    (run-trial, the wrapper, restore-after-hang including `--init-journal`), after every cleanup:
    the fenced verification on the current boot, printed last: `RECOVERY restored (verified
    8763860c…)`, or `RECOVERY MAY BE ARMED: <why> (...)` with exit 3. A trial's own failure is
    printed separately and never changes that rule. rc 2 and 6 are gone. The wrapper's preflight
    check is never reused; its RESULT line comes just before its own fresh verdict. rc 4 only for a
    definite refusal before the reboot command started: refused by `rt-op.sh`, or not started
    within the wait and withdrawn under the phone's lock (S102). `--make-record` moved to
    `modem-m1-make-record.sh`.
  - **The capture in a Windows job object (B, S105-S107).** `capture-launcher.ps1` (pinned sha256
    `08128e0e…`, a private read-only copy runs) creates a job with KILL_ON_JOB_CLOSE (no breakaway),
    assigns itself to it (`AssignProcessToJobObject(GetCurrentProcess())`), writes `<its Windows
    pid> job`, and runs the pinned capture in its own process. The supervisor's deadline is a
    monotonic loop that never waits on a query; the capture has ended when the launcher has exited
    with its job in place; to stop it, the supervisor creates the launcher's stop file, and only
    if the launcher is still alive 5 s later, `taskkill /PID <its self-reported pid> /F`. CIM is
    gone. A launcher without its job (exit 97, or no `job` in its report), a timeout, or a
    survivor is rc 5.
  - **Signals (D, S102-S104).** From the reboot handoff to the exit, a second signal escalates at
    once: the capture's stop file is created (not waited for), the handoff is printed, exit 3, no
    restore and no more waiting. The wrapper keeps its traps, forwards the second TERM and stops
    too. A signal after a dispatch is journaled launches nothing (the exit restore cancels the
    open dispatch); a signal between starting `run-trial.sh` and recording its pid is deferred.
    One absolute deadline (`RTJ_DEADLINE`) bounds the library's waits during the wrapper's exit;
    `run-trial.sh` as a whole is bounded (2 h); readiness checks its deadline in every state.
    Every adb call runs in the background and is waited for interruptibly (`rtj_wait`, `rtj_q`),
    and `log` writes to the tools' saved stdout (fd 5), so a message from a signal handler is never
    lost into an adb answer being parsed (found while testing this round).
- **Reproduced first.** Device side: against 17b, the new device cases fail (`run-trial-test.sh`
  55 of 289 checks fail, every new S81-S91 case among them). PC side: the round-18 test with 17b-compatible capture mocks, against the installed 17b
  scripts: 178 of 308 checks fail, every S101-S109 case among them (except the late-exit case of S105: 17b too stopped that capture at its deadline); the wrapper test against the 17b wrapper: 56 of 142 checks fail, among them the owner, NV-sampling race, verdict race, second TERM, outer deadline and `--make-record` cases.
- **Tests.** `run-trial-test.sh` **322 checks** and `modem-m1-run-test.sh` **143 checks**
  (gekko; the wrapper suite also on the PC); on the PC (real Windows): `capture-launcher-test.sh`
  **4 checks** (a capture's `ping -t` child and `cmd /c ping -t` grandchild die with the launcher:
  stop file, `taskkill /F` without `/T`, the capture's own exit) and `capture-supervisor-wintest.sh`
  **6 checks** (`run-trial.sh`'s supervisor code, unchanged, with the real launcher, PowerShell and
  `taskkill`: a capture that exits, one past its deadline, one stopped early).
  - Mutants: `run-trial-mutants.sh` ****150/150 killed** (149 by an assertion, 1 by the watchdog)** and `modem-m1-run-mutants.sh` ****42/42 caught** (all by an assertion)**. (S110) Each
    result is classified: killed by an assertion, killed by the watchdog, survived, or a harness
    error (no failed check); a mutant that does not change its file or does not parse fails the
    run.
  - Not covered by a mutant (no test can schedule it): the deferral between starting
    `run-trial.sh` and recording its pid, the capture's post-deadline exit check (the supervisor
    stops it at the deadline first), and the outer deadline on the wrapper's restore step.
  - The first full mutation run found 8 survivors and 10 mutants whose only kill was a timing
    check that flaked under 10 parallel jobs (S73's refusal record, S72's restore wait, a stop
    bound). The timing checks were made load-independent, and new cases kill the rest: a NUL inside
    an otherwise valid line, a start after its dispatch had failed, a competing flash that ends
    honestly between the two checks of a verification (the generation), a clear journal with a lying
    device read (the PC's own read-back), a verify without an id on an unresolved slot, a dead
    keeper (the lock free, the parent registered), a hanging `get-state` during the second TERM, the
    promptness of the second TERM, a TERM during the flash (no capture after it) and a TERM after
    the reboot step had returned. Two retargeted mutants replaced two that had become equivalent;
    one wrapper mutant (the ESC guard of `on_exit`) is equivalent and documented. Every changed
    mutant and every mutant first killed by a changed check was run again on the final tests.
  - On the PC (Git Bash) the suites pass except timing bounds tuned on gekko: the PC is slower,
    and those bounds were widened (each of those runs ended safely: INDETERMINATE or a refusal,
    never a false verdict). (One PC run also hit a Windows file-handling failure in the mock
    phone's private-copy step, handled fail-closed.)

**Round 17b: a fenced verification, the return path after a signal, a reboot that may happen once
its command started, the capture's whole Windows process tree, a lock that is tried again, and
the durability facts (Sol R11 and R11c, both partial, on round 17; rehearsal A2; 2026-11-20; for
Sol review).** Sol R11 and its third attempt R11c were both stopped by the provider's content
filter partway through. R11 reproduced (a) and (b) with targeted mocks; R11c confirmed them and
reproduced (e) and (f). The real-device rehearsal (`REHEARSAL-r17.md`, parts A0-A2
on 2026-11-20, logs in `trial-romram-20261104/rehearsal-20261120/`) passed A0 and A1 and stopped
at A2 on a liveness defect, (c). The owner asked for (d). No kernel or ramdisk change; the r8
packs and the `modem-m0-r8` qualification are unchanged. Sleep trials and M1 stay on hold.
- **(a) R11 #1: a verification beside a competing write.**
  - Before, `rtj_final` read the journal, then RECOVERY, with nothing between them. A flash
    dispatched or in flight at that read was not seen.
  - The mocks reproduced it:
    - `restore-after-hang.sh` said `RECOVERY already the normal image` and the flash landed after;
    - the wrapper said `RECOVERY not armed (verified normal in this run)` while RECOVERY became the
      other image;
    - its preflight passed beside a flash in flight;
    - a trial rebooted into a competing flash's image.
  - Now `rt-op.sh verify <boot> <sha256>` reads RECOVERY under the same lock as every write. It
    is refused unless the journal is valid and clear, so nothing is dispatched or open. It prints
    the journal's generation (line count and last line) and writes no journal line.
  - `rtj_verify` runs it twice, with the PC's own read-back between the two. Both checks must
    pass with the same generation, so no op was dispatched, started or ended around the PC's
    read.
  - It serves every verification: `rtj_final`, every `done`, the `run-trial.sh` and wrapper
    preflights, the wrapper's final check and `restore-after-hang.sh --status`. Only
    `--init-journal` is left out: before the journal exists no op can be admitted.
  - A `done` that is answered as not verified is a definite failure (`unverified`). For the
    flash that is rc 1, with RECOVERY restored and verified and no reboot. A verification with no
    checked answer stays uncertain.
- **(b) R11 #2: a TERM while the reboot was pending.**
  - Before, `run-trial.sh` ended at the signal. The phone then rebooted into the trial and came
    back with the trial image still in RECOVERY. The exit restore had been fenced by the pending
    request, which was right, but nothing followed the phone.
  - Now, once the reboot op is launched, the first signal is deferred through the return. The
    capture is stopped, the phone is followed through its reboot and return, and RECOVERY is
    restored and verified. Then the exit status is 129/130/143; 2, 3 and 6 keep their meaning.
  - A second signal stops at once. The exit restore acts only where the journal allows it,
    never under a pending request. Unless RECOVERY is then verified, the exit status is 3 and
    the log says `RECOVERY MAY BE ARMED: ...`. That line names the run sheet step ("Interrupted
    after the reboot request") and `--reboot-first <id>`.
  - A capture supervisor stopped by a TERM that reached it is logged as stopped, not as a
    timeout.
- **(e) R11c: a reboot command that queued the reboot and then failed or was killed.**
  - Before, `rt-op.sh` journaled `failed reboot-cmd` for a non-zero exit, which closed the
    request. `run-trial.sh` then took it as a definite refusal (rc 4) and restored, writing
    RECOVERY on a boot whose reboot was still queued. The mocks reproduced it, with a reboot
    command that queues and then fails, or is killed.
  - Now, once `requested` is journaled, the reboot command is started, and only then, the reboot
    may happen whatever the command's exit status. A non-zero status adds only the informational
    `rejected <op> <pid> reboot-cmd`, which closes nothing, and the validator reads a `failed`
    after `requested` as damage.
  - No write is admitted on that boot until a confirmed different boot; the admission rule was
    already `reboot-pending`. `run-trial.sh` then gives TRIAL INDETERMINATE, rc 3, with
    `--reboot-first <id>`. rc 4 is now only a refusal before the command started.
  - "Launched at all" is covered without a new rule:
    - the reboot command runs only after `requested` has been journaled and read back;
    - a reboot op that started but has not journaled `requested` holds the lock (`open-op`), or
      is dead and never ran the command;
    - a dispatched reboot op that has not started is cancelled, under the lock, by any restore,
      and its late launch then refuses (`not-dispatched`, mock `reboot-late-launch`).
- **(f) R11c: the capture's whole Windows process tree.**
  - Before, the supervisor recorded success when the capture's MSYS process exited, although a
    native (non-MSYS) child of it was still running. MSYS's `/proc` does not show such a child.
  - Now the supervisor follows the tree by Windows pid:
    - from `Get-CimInstance Win32_Process` (ProcessId, ParentProcessId, CreationDate);
    - each child no older than its parent, so a reused pid is not followed;
    - snapshotted every 10 s while the capture runs (a child that ends early keeps its children
      linked), and again at the end.
  - A member still running when the capture exits:
    - is recorded (`tree <windows pids>`) and terminated by its own Windows pid
      (`taskkill /PID <pid> /T /F`);
    - is reported if it survives the grace (`survivor - windows <pids>`);
    - makes the capture a failure (rc 5, output judged from the `*.at-stop.*` snapshot).
  - A tree that cannot be checked (no Windows pid, or a failed query) is also a failure, never a
    success.
  - The deadline stop does the same for native members that `taskkill /T` can no longer reach.
  - Residual: a native grandchild whose parent started and ended between two snapshots is not
    linked to the tree; the snapshot interval is `CAP_SNAP`. On the PC the query's cost is to be
    timed in rehearsal B1.
- **(c) Rehearsal A2: liveness.**
  - On the phone, the newer of two racing restores sometimes gave up (`rejected ... busy`) in 6
    of 10 rounds. The older one held the lock only to refuse itself, so nothing ran.
  - The mock's racing check had allowed zero starts.
  - Now `rt-op.sh` tries a busy lock again once a second for 10 s (`TAKEWAIT`), well under the
    PC's op wait.
  - The PC sees a refused worker through `state` (`rejected=<n> last=<reason>` on a dispatch that
    has not started) and reacts at once, not after 240 s:
    - a restore is dispatched again with a new nonce;
    - a flash fails clearly (`rejected-busy`, rc 1, RECOVERY restored);
    - a reboot is a definite refusal (rc 4).
  - The racing check now requires exactly one start, the newer op's. The rehearsal's own
    reproduction (`phone/a2.sh`) is a mock case.
- **(d) Durability with `/data` mounted `fsync_mode=nobarrier`.** The facts come from the 4.9
  source at gekko `/root/crownlte-hid-kernel` (`8665533d`), toybox `dd`, and the mount line
  recorded in the rehearsal (`00-state.log`). That line has `flush_merge` and
  `fsync_mode=nobarrier`, but not the `nobarrier` mount option.
  - **The RECOVERY write is flushed, whatever /data's options are.**
    - `rt-op.sh` writes with `dd ... of=/dev/block/by-name/RECOVERY conv=fsync`. Toybox `dd`
      calls `fsync()` on the output after the copy; if that fails it exits non-zero (`perror_exit`,
      in 0.8.4 and current). A failed write exits non-zero too.
    - On a block device, `fsync()` is `blkdev_fsync` (`fs/block_dev.c:377`). It runs
      `filemap_write_and_wait_range`, then `blkdev_issue_flush` (an empty `REQ_PREFLUSH` bio,
      waited for). Only `-EOPNOTSUPP` is ignored; any other error fails the fsync, so `dd` fails
      and the op ends `failed dd`, never `done`.
    - The flush is dropped only if the queue reports no volatile write cache
      (`generic_make_request_checks`, `block/blk-core.c:2003`; `QUEUE_FLAG_WC` comes from the
      disk's WCE bit, `drivers/scsi/sd.c:156`). Then the device itself declares completed writes
      durable.
    - The mount options of /data play no part in this. Still to read on the phone (read-only,
      at the next approved session): `/sys/block/sda/queue/write_cache`. It does not change the
      conclusion.
  - **Journal appends are flushed by `sync`, not by fsync.**
    - `jput` appends, runs `sync` (toybox: `sync(2)`) and reads the tail back.
      `fsync_mode=nobarrier` only drops the flush inside f2fs's fsync (`fs/f2fs/file.c:367`), which
      the journal never uses.
    - `sync(2)` (`fs/sync.c:357`) calls `sync_fs(wait=1)`, that is `f2fs_sync_fs` →
      `f2fs_write_checkpoint` (CP_SYNC). The checkpoint's last page goes as META_FLUSH with
      `REQ_PREFLUSH`, plus `REQ_FUA` because the `nobarrier` mount option is absent
      (`fs/f2fs/data.c:679-681`).
    - Residual: `sync(2)` returns 0 even when f2fs has stopped checkpointing (`f2fs_cp_error`,
      `SBI_CP_DISABLED`). So the journal's durability is assumed, not proven, and loss is
      analysed below.
  - **Every loss fails closed.** A power cut can drop the lines appended since the last
    checkpoint, tear the last line, or leave zeroed blocks. It cannot add a line. On the next
    boot each case reads as follows:
    - a torn last line is `unterminated` or `malformed`: **damaged**;
    - zeros with their newline are malformed: **damaged**. If the newline is zeroed too, the
      reader drops the NUL bytes (bash; mksh to be checked) and the case equals a lost line;
    - a lost close (`done`, `failed`, `abandoned`) leaves the write started on an earlier boot:
      **unfinished**, fenced until review;
    - a lost `start` before a kept `done`, or a lost `dispatched` before a kept `start`, is
      **damaged**;
    - a lost `requested` leaves the reboot op dead on an earlier boot, closed as abandoned. A lost
      `confirmed` is reboot-happened and is confirmed again. A lost `cancelled` leaves a dispatch
      of an earlier boot that can never run (stale-boot);
    - a lost journal is **damaged** (missing after init) or, without its marker, uninitialized.
      `--init-journal` then requires a verified normal RECOVERY.
  - **What a loss can do, and why it is harmless.**
    - A loss can make the journal look clear while RECOVERY holds an image, for example when a
      flash's dispatch, start and done are all lost.
    - That never reads as "RECOVERY normal": no tool infers RECOVERY's content from the journal.
      Every success verdict reads RECOVERY itself, fenced, on the current boot, and after a power
      cut that read comes from the device, not a cache.
    - An old `done` is never trusted: `rtj_dispatch` accepts only its own op's `done`, on the
      same boot, after a fenced read-back. So the journal-based check the owner suggested (read
      RECOVERY after a reboot before trusting an old `done`) is already the rule everywhere.
    - The fence's other job, stopping a late write, needs no durability across a power cut:
      every op is bound to the boot it was dispatched on (`stale-boot`), and every writer dies
      with the boot.
  - **Result: no fail-open path, no code change for (d).**
    - A new mock sweep covers it: a trial's journal (flash done, reboot requested) kept to every
      line count, torn in every line and with every line zeroed, the phone on a new boot and
      RECOVERY holding the trial image.
    - `--status` is never 0, and the restorer either restores and verifies or refuses (21
      cases). The mutant `rah-status-trusts-journal` is caught.
- **Tests.** `run-trial-test.sh` **255 checks** and `modem-m1-run-test.sh` **135 checks**, on
  gekko and the PC (Git Bash).
  - Run against the round-17 scripts: in `run-trial-test.sh` 47 of 255 of the checks fail, and
    the two new wrapper races fail. Run against 17b before (e) and (f): 16 of 255 fail, among
    them every (e) and (f) case.
  - Mutants: `run-trial-mutants.sh` **107/107 killed** and `modem-m1-run-mutants.sh` **41/41
    caught**.
- **Rehearsal.**
  - With 17b installed, A2-A7 and part B can resume on the phone from A0, once the owner says
    so. A2 now expects exactly the newer op to start. New: A2b (the fenced verification), A2c (a
    reboot command that fails after the request), the native-child case of B1, and C5 (a TERM
    after the reboot request).
  - Also to record at that session, read-only: the queue's `write_cache`, and mksh's handling of
    NUL bytes.

**Round 17: one device-side authority (Sol 6.2 R10c on rounds 14-16: CHANGES, hold sleep and M1;
2026-11-20; for Sol review).** Sol confirmed several points:
- the installed scripts matched the build-host copies;
- the suites passed;
- the two round-14 blockers are closed;
- the Windows pid mapping with `taskkill /T` works.
It reproduced nine new findings, S72-S80. The owner chose to simplify rather than patch. Only PC
tools and run sheets changed: no kernel or ramdisk rebuild, no repack; the r8 packs and the
`modem-m0-r8` qualification are unchanged.
- **One device-side authority** (rom-ram `0380746`).
  - The phone's `rt-op.sh` performs every RECOVERY write AND every reboot request: ops `flash`,
    `restore`, `reboot-recovery` and `reboot-system`.
  - Each op has a fresh nonce from the PC, is journaled (`dispatched`) before its launch, and is
    admitted under one lock against the boot the PC authorized, read inside the lock.
  - S72: a busy or duplicate worker is journaled as `rejected` under its own pid and never closes
    an op.
  - S73: a reboot is `requested`, then issued by `rt-op.sh` itself. While a request of the current
    boot is open, no write is admitted; only a confirmed different boot closes it. A late reboot op
    of an earlier boot fails `stale-boot`. The PC never sends `adb reboot` any more.
  - The lock is a symlink, `rt-lk.<boot_id>` pointing to `<pid>:<nonce>`. `ln -s` creates it with
    its owner, so there is no window between creating the lock and publishing its owner, and one
    `rm` removes it. A stale `.brk` fails closed.
- **A strict journal (S74).**
  - It is a new file, `/data/local/tmp/rt-journal2`, with an init marker.
  - One validator, in `rt-op.sh`, is used by every reader; the PC asks it (`state`) and never
    parses the journal.
  - Any malformed or truncated line, unknown verb, same-boot confirm, boot going back, reused
    id, start without a dispatch, unterminated last line, or missing journal after init is
    `damaged`: everything is fenced (manual recovery: run sheet).
  - A missing journal is never recreated: `restore-after-hang.sh --init-journal` is the explicit
    step.
- **Durable results (S75).**
  - `done` is written only after `dd conv=fsync`, `sync` and a matching read-back, and its append
    is verified (else the op stays open).
  - The PC accepts it only when its own read-back of RECOVERY matches; a hash counts only from a
    successful adb call with an exact 64-hex answer.
  - Messages show only verified hashes (the extra unchecked `BOOT` line of the restorer is gone).
- **Byte binding (S79).**
  - `rt-op.sh` copies the staged image into the root-only `/data/local/tmp/rt-priv/<nonce>/`,
    hashes that copy, and writes from it.
  - `run-trial.sh` executes a private, read-only copy of the capture script.
  - The wrapper passes the completed image's digest and the pinned capture digest.
- **The capture supervisor (S76, S77).**
  - A background supervisor launches and owns the capture, so the deadline holds while the main
    flow is in a slow adb call; `09` is nine.
  - `taskkill /T /F` gets only the capture's Windows pid (none: no call). Every process of the
    tree is checked, survivors are reported by Windows pid, and a survivor's output is judged
    only from the snapshot taken at the stop.
- **Exit status (S78).**
  - A signal deferred over the restore is consumed after it.
  - The wrapper's status follows its final verification: 3 whenever its RESULT says RECOVERY may
    still be armed, with `run-trial.sh rc=<n>` logged.
  - rc 4 is only a definite refusal before the reboot was issued; an unchanged boot is rc 3; rc 1
    before the preflight's RECOVERY check verified nothing about RECOVERY.
- **S80.**
  - `modem-m1-dumps.sh`: hard escalation (`timeout -k`) on every call, and a bounded cleanup of
    the whole process tree.
  - The wrapper waits for `run-trial.sh` at most 15 min after a signal, and never verifies beside
    one that is still running.
- **Reproduced first.** Against the round-16 scripts, every Sol case fails in the old harness:
  S72; S73 (`dd-restore-start`, then `rebooted recovery=<trial>`, then `dd-restore-end`); S74 x3;
  S75 x3; S76 x3; S77 x2; S78; S79 x2. The wrapper fails S78, S79 and S80. The dump script's new checks fail on the original: 16 of 113 (Linux), 17 (Windows).
- **Tests:**
  - `run-trial-test.sh` 194 checks (gekko, PC);
  - `modem-m1-run-test.sh` 133;
  - `modem-m1-dumps-test.sh` 113.
  Mutants: `run-trial-mutants.sh` 81/81 killed; `modem-m1-run-mutants.sh` 39/39 caught; `modem-m1-dumps-mutants.sh`
  68/68 killed (Linux), 69/69 (Windows).
- **Rehearsal.** Sol requires a real-device rehearsal before any further trial. The plan is in
  rom-ram `REHEARSAL-r17.md`; it has not been run (the owner approves it):
  - on the phone, scratch files only, no RECOVERY write: competing claims, a killed writer whose
    group lives on, the lock's crash windows, terminal journal failures, damage, and a delayed
    request across a normal reboot;
  - on Windows: survivor identification and reopening the COM port;
  - an attended non-M1 end-to-end trial (`modem-m0-r8`) with an independent RECOVERY read-back.

**Round 16: a capture supervisor and the expected image digest (2026-11-20; for Sol review).**
From the serial-capture investigation (`C:\Users\Patrick\tools\capture-loss-investigation.md`
16.2 and its S34 follow-up). Only `run-trial.sh` changed. No kernel or ramdisk rebuild, no repack;
the r8 packs and the `modem-m0-r8` qualification are unchanged.
- **The capture supervisor.** `run-trial.sh` never waits for the capture past capture-seconds
  + 15 s from its start. .NET's synchronous serial write and dispose have no in-process exit
  bound (S32), so the bound is the runner's.
  - At the deadline it logs `capture timed out after <n>s` and requests termination of the
    capture's process tree: one `taskkill /PID <windows pid> /T /F`, then TERM to every process
    of the tree as seen under /proc.
  - It waits at most 5 s from the request, then goes on either way, logging `capture exited after
    the termination request` or `capture still running 5s after the termination request (pid
    <n>): left alone`. TerminateProcess can be delayed by pending serial I/O.
  - A timed-out capture is a capture failure: rc 5, `TRIAL FAILED: capture timed out after ...`,
    `capture-timeout`/`capture-stop` in `trial-progress.log`. The bytes captured so far are kept.
  - The journal, the reboot request, the return wait and the RECOVERY restore run exactly as
    after a normal capture.
  - The other places that stopped the capture (a refused reboot, TRIAL INDETERMINATE, the EXIT
    cleanup) use the same bounded stop.
  - A non-numeric capture-seconds is refused.
- **The expected digests (S34 follow-up).**
  - An optional 4th argument, or `EXPECT_IMG_SHA256`, gives the expected sha256 of
    `<trial-dir>/recovery.img`. Both may be given and must then agree; case does not matter.
  - The image is hashed once, and anything else is refused before the phone is touched.
  - The copy staged on the phone must have that digest, and that copy is what is flashed.
  - `EXPECT_CAP_SHA256` does the same for the capture script, before the phone is touched and
    again right before the flash.
  - Without them nothing changes: the sleep-trial call and `modem-m1-run.sh` pass three arguments.
- The rc table, its precedence and the log lines the run sheets use are unchanged.
- **Tests:** `run-trial-test.sh` 160 checks (gekko, PC Git Bash). Capture stubs:
  - one whose write never returns;
  - one whose close never returns;
  - one with a child process;
  - one that ignores termination (with a fake taskkill that only records);
  - a TERM while that last one runs.
  For each the checks are: rc 5, the timeout recorded within the deadline, the stop within the
  grace, one tree termination, the RECOVERY steps as usual, and the stub stopped or left alone.
  The digest cases: image and capture script, matching, different, conflicting, invalid,
  staged copy differing, changed before the flash.
- **Against the round-15 runner:** every hanging case blocks until the test's 300 s limit, with
  RECOVERY not restored. In the digest-only run, 9 of 75 checks fail: a different image or
  capture script is flashed with rc 0.
- **Mutants:** `run-trial-mutants.sh` 75/75 killed (17 new).

**Round 15: two release blockers in the RECOVERY journal (Sol 6.2 R10 of round 14; 2026-11-19).**
Sol R10 was cut off twice by the reviewer platform's content filter (not a finding), but first
reproduced two release blockers with its own fixtures, and named three untested paths
(dispatches that have not logged a start, failed journal writes, the manual override of a
pending reboot). The wrapper and dump suites passed its fixtures. No kernel or ramdisk rebuild,
no repack; the r8 packs and the `modem-m0-r8` qualification are unchanged.
- **B1: a restorer returned rc 0 before a delayed flash changed RECOVERY.** A dispatched flash
  whose `rt-op.sh` had not yet written its start line was invisible to the journal. The fix (the
  owner's design):
  - the PC journals `<id> <op> dispatched <boot>` and reads it back before it launches
    `rt-op.sh`; an open dispatch (no start, end or cancel) counts as open everywhere. A dispatch
    stamped with another boot can never start (`rt-op.sh` checks the boot), so it is ignored;
  - `rt-op.sh` (rom-ram `682ce4d`) is serialized by a lock, `mkdir /data/local/tmp/rt-lock.<boot_id>`
    holding its pid. The boot id in the name replaces a cross-boot stale rule (a lock of an
    earlier boot has no effect); on the same boot a lock is stale only when its holder pid is gone
    as a process and as a process group (its `dd`), and it is broken under a second lock after a
    re-check;
  - holding the lock, `rt-op.sh` writes only if its own dispatch is in the journal, stamped with
    this boot, not started, ended or cancelled, and the newest open dispatch (a flash must also
    be the only one). A restore first appends `<id> <op> cancelled <restore id>` for every other
    open dispatch, so a late launch refuses (`failed cancelled`, or `busy` while the lock is held)
    without writing;
  - a restorer returns 0 only when the journal shows nothing open (no dispatch, no write, no
    pending reboot) and RECOVERY, read after that, is `8763860c…`. An open dispatch is never
    "nothing to do": a restore is written even over a normal RECOVERY, and it cancels the
    dispatch;
  - `run-trial.sh`: a flash that has not started within the wait is no longer "uncertain"; the
    exit restore cancels it (rc 1). A flash whose dispatch could not be journaled was never
    launched (rc 1, nothing armed).
- **B2: a same-boot override let a restore overlap a delayed reboot.**
  `restore-after-hang.sh --accept-unfinished` no longer closes a `reboot pending`/`indeterminate`
  of the current boot; nothing writes RECOVERY under it. Only a new boot ends it:
  `--reboot-first <id>` journals its own request as pending, asks for a normal reboot to the
  system (`adb reboot`, which boots BOOT, so a trial image still in RECOVERY is not started by it),
  waits at most 15 min for a NEW 4.9 boot id, confirms the entries and restores. No same-boot path
  was kept: none is needed, since a normal reboot is always available while the phone answers adb,
  and without adb nothing can be written anyway (Odin).
- **Journal failures.**
  - Every append, on the PC and on the phone, is synced and read back. The PC requires the phone's
    own `@rtj-ok` after `echo >> && sync`, then the line in a fresh read.
  - The whole journal is read. Round 14 read the last 80 lines, so later lines (refused preflights)
    could hide an open entry. Its `touch && tail; echo @rtj-end` also printed the end marker after
    a failed read, so an unreadable journal read as empty. A missing journal is unreadable, except
    to the preflight append, which creates it.
  - `rt-op.sh` stops with `failed journal` (exit 4) before touching RECOVERY; the PC reports
    `RECOVERY STILL ARMED` (rc 3), never 0.
  - A liveness check without an answer (or with a pid that is not a number) counts as running,
    not as gone.
- `restore-after-hang.sh --status` reads the journal state and RECOVERY's hash; it writes nothing.
  The run sheet's journal pre-check uses it, and adds a one-time probe that a second `mkdir` of an
  existing directory fails on the phone (toybox; the mocks show it, the phone has not run it yet).
- **Exit codes:** numbers and precedence unchanged. rc 1 also covers a flash that did not start
  within the wait (cancelled by the exit restore); rc 3 also covers a journal that cannot be read
  or written.
- **The phone facts** the owner measured (mksh R59, toybox): `setsid sh -c ... &` gives pid = pgrp
  = sid, a background child shares the group, `kill -0 -- -<pgid>` works while the group lives,
  `sha256sum` prints `<64 hex>  <path>`, `dd conv=fsync` works. The mocks run `rt-op.sh` with bash,
  since dash and busybox ash reject `kill -0 -- -<pgid>`; each launch is its own process group (job
  control), so the group test is real.
- **Tests** (section 7): the fake adb now runs the phone-side journal, lock and liveness commands
  for real (bash) on the mapped files, and the launch can arrive late. Every new case was first run
  against the round-14 scripts:
  - `run-trial-test.sh` 125 checks. Against round 14: 41 of the 121 checks then present fail (B1: the restorer's rc 0, then the late flash wrote the trial image; the same-boot override rc 0; every journal-failure and lock case);
  - `modem-m1-run-test.sh` 130 checks (one new: an open dispatch with RECOVERY normal must be
    restored over, not "verified"); against the round-14 library that case fails (verified with
    0 writes), the rest pass;
  - mutants: `run-trial-mutants.sh` 58/58 killed, `modem-m1-run-mutants.sh` 35/35 caught.
  `modem-m1-run.sh` and `modem-m1-dumps.sh` are unchanged (the wrapper uses the library).

**Round 14: phone-side journaled RECOVERY writes (Sol 6.2 R9 of round 13; 2026-11-19).** Sol R9
(CHANGES REQUIRED, S63-S71) reproduced, with its own mocks:
- HUP mid-flash restoring over a live flash;
- an interrupted wait recorded as done;
- an adb client failing while the remote `dd` finished later and replaced the verified image;
- a reboot accepted late and restored under;
- one transient `offline` ending the reboot watch;
- the owner handoff racing the automatic restore;
- journal gaps on SIGKILL;
- launch evidence from host-side sends only;
- unbounded wrapper adb calls;
- the C20-L counter branch;
- the dump cleanup racing an in-flight connect.
The owner decided to fix S63/S64/S65/S67/S69 at the root. No kernel or ramdisk rebuild, no repack;
the r8 packs and the `modem-m0-r8` qualification are unchanged.
- **One phone-side journaled operation per RECOVERY write**, `rt-op.sh` (rom-ram `c98bbc8`), started
  detached (`su -c 'setsid sh /data/local/tmp/rt-op.sh <op> <id> <src> <sha> ... &'`). It journals
  to `/data/local/tmp/trial-journal`, with a `sync` after every line:
  - `<id> <op> start <pid> <boot_id>`;
  - then the `dd conv=fsync`, a sync, and the partition read back;
  - then `<id> <op> done <sha256>`, or `failed <reason>` (no-source, source-sha, busy and bad-*
    write nothing; dd may leave a partial write).
  The pid is also the writer's process group (setsid), so "still running" includes its `dd`.
- **One library, `rt-journal.sh`,** is used by `run-trial.sh`, `restore-after-hang.sh` and the
  M1 wrapper:
  - the PC never trusts an adb client's exit status for a write: it polls the journal (bounded)
    for the operation's own done/failed line;
  - no write is dispatched while a write runs (it waits, bounded), after a write from another
    boot without an end, or under a reboot pending on the current boot;
  - a write whose writer and `dd` are gone on this boot is closed `abandoned`;
  - reboot requests are journaled (`pending` before sending, then `confirmed` on a new 4.9 boot,
    `refused` before dispatch, or `indeterminate`);
  - a missing or unwritable journal refuses before arming.
- **The reboot.** RECOVERY is restored only after a confirmed NEW 4.9 boot, or after a refusal
  that is definite before dispatch: adb's own `error: device offline`, `no devices`,
  `unauthorized`, `not found` or `more than one`, with its own exit status (the test caught
  run-trial.sh taking a pipe's status here).
  - The transport state is parsed exactly (device, offline, unauthorized, none), and "gone"
    means `none` three polls in a row, each capped to the grace left.
  - When the old boot is still there after the grace period, or after the return, the result is
    TRIAL INDETERMINATE: rc 3, nothing restored.
  - An unreadable boot id after the return is rc 6 and restores nothing; the precedence is 4,
    then 6, then 5.
- **Signals** (HUP, INT, TERM) are deferred over the whole dispatch and confirmation, and over
  the reboot request. UNCERTAIN is set before CRIT is cleared, and the EXIT cleanup goes through
  the journal. Every adb call is bounded with `timeout -k`, the wrapper's included (S69).
- **S66:** the owner's go-ahead comes only after window 1 has exited. `restore-after-hang.sh`
  refuses:
  - while a `run-trial.sh` or `modem-m1-run.sh` runs;
  - while the journal shows a write from another boot without an end, or a reboot pending on
    this boot.
  `--accept-unfinished <id>` closes one reviewed entry.
- **S68:** a ROM-RAM capture also needs the device's `ROMRAM container outer_pid=... started`
  record in this attempt's serial file.
- **S70:** every `cache_dropped` increase that could overlap C20-L's interval makes C20-L
  INCONCLUSIVE, unless the affected span is independently bounded outside it.
- **S71:** the dump cleanup lets an in-flight `adb connect` settle before it disconnects. The
  script's terminal output is kept on its own descriptor, so a trap during a redirected command
  still reaches the terminal.
- **The sleep trials** (romram `romram-adb-audio-pid1-sleep`, `int16-sleepu-r12`) keep their call.
  Their run sheet now collects `run-trial.sh`'s final status and rc, `trial-progress.log` and
  `journal-tail.txt` before any interpretation or retry, and lists the rc meanings.
- **Tests** (section 7), with mocks modelling:
  - a client returning before the remote write ends, or failing while it goes on;
  - a late reboot acceptance;
  - transient offline, unauthorized and none states;
  - HUP;
  - SIGKILL of the PC script and of the phone-side writer.
  Results:
  - `run-trial-test.sh` 71 checks, mutants 30/30 killed;
  - `modem-m1-run-test.sh` 129, mutants 35/35 caught;
  - `modem-m1-dumps-test.sh` 91, mutants 49/49 killed.
  The dump mutants exposed a lost space in the test's own `pinned()`, which had made that check
  always pass; it is fixed.

**Round 13: the RECOVERY handoff fenced (Sol 6.2 R8 of round 12; 2026-11-19).** Sol R8 (CHANGES
REQUIRED, S53-S62) confirmed the agent-operates decision once the RECOVERY handoff is fenced, the
C20-L tail exception, the 0.16/0.94 s tails, the fixed capture hash, the window-2 trigger, the
dump extension and the C22 bracketing; its targeted mocks exposed the gaps below. No kernel or
ramdisk rebuild, no repack; the r8 packs and the `modem-m0-r8` qualification are unchanged.

The owner handed over the PC scripts `run-trial.sh` and `restore-after-hang.sh`. They are now in
rom-ram `modem-m0m1` (`a79bbea`) with a mocked test, `run-trial-test.sh`: a fake adb whose reboot
takes the phone away and brings it back with a new boot id, a fake capture and an identity
`cygpath`. They are installed on the PC atomically, with dated backups.

Kept as before:
- the preflight refusals;
- the attempt archiving, now also of `trial-progress.log`;
- the `ANDROID_SERIAL` default pin;
- the meanings of exit 0-5. rc 2 (the phone did not return) is now kept: before, the EXIT trap
  turned it into 3;
- every log line the wrapper and the run sheets use;
- the sleep trials' call `RETURN_SECS=600 run-trial.sh <dir> 470 romram-capture.ps1`.

Fixes:
- **S53:**
  - `run-trial.sh` runs the flash write, the reboot request and every restore write in the
    background and waits for them, so INT/TERM are deferred until the call has finished, then
    handled;
  - each step is appended to `trial-progress.log`; an adb write that times out is
    `<step>-uncertain`, and nothing is written over it;
  - `modem-m1-run.sh` (`6efb1a1`) does not read RECOVERY when that log ends with a step in flight or
    uncertain, and reports RECOVERY possibly armed (verify after the phone is back);
  - the RUN-SHEET requires the agent's explicit go-ahead before every owner action (force
    restart, Download mode, Odin Start), and allows stopping window 1 only with `kill -TERM`.
- **S54:** the extra-transition FAIL rule covers (T_on, T_td] (C16 too). `OFFLINE -> BOOTING`
  (C10) is required; crash lines fail from T_launch on.
- **S55:**
  - two valid boot ids that differ: unreadable before arming is a refusal; unreadable after the
    return is new rc 6 (INDETERMINATE), with RECOVERY restored and verified; the same boot id is
    rc 4;
  - positive launch evidence from this attempt's `capture.log`: `done bytes=` above 0, and
    `probeSent=True` where the capture reports it, else rc 5;
  - the wrapper also requires `PROBE + ROMRAM-START sent` after rc 0, and reports rc 6 as
    `M1 INDETERMINATE`.
- **S56:** after `adb reboot recovery` the 4.9 transport must go away within 60 s. If the same 4.9
  boot is still there, the capture is stopped and reaped, RECOVERY restored and verified, rc 4.
  A present transport with another or no boot id is ambiguous: the run goes on.
- **S57:** elapsed-time deadlines and every adb call bounded by `timeout`, in `run-trial.sh`
  (return 420 s, boot_completed 600 s, AshLooper 600 s) and `restore-after-hang.sh` (adb 15 min,
  boot_completed 10 min, each call capped by what is left; a write not finished in 120 s is
  reported RECOVERY STILL ARMED and not repeated).
- **S58:** an unexplained `cache_dropped` increase reported at or after T_launch makes C20-L
  INCONCLUSIVE (unresolved). A cut at a frame boundary leaves no malformed line, because
  `romram-handshake.h` adds its newline only mid-line. The 2.0 s tail allowance stays.
- **S59:** the owner's Download-mode sequence (Power + Volume Down held, Bixby added as the screen
  blanks, Volume Up once at the warning); Odin's ID:COM must show a port; AP = the verified tar
  only; Auto Reboot, Re-Partition and Nand Erase unticked.
- **S60-S62:** `modem-m1-dumps.sh` (`b9eb3d4`):
  - an integer rate threshold (count × 100 ≥ 1000 × centiseconds);
  - one logged endpoint cleanup for the helper-failure, refusal, signal and normal exits;
  - a tracked reconnect;
  - identity and `adb root` over the same `-t <transport_id>`, with the transport reacquired
    after the restart and the post-root check kept.

Tests (section 7). Each mutant runner first runs the unmutated test (baseline); the signal cases start the script with `env --default-signal=INT,TERM`, so they also hold under a detached runner:
- `run-trial-test.sh` 51 checks (gekko and PC), mutants 18/18 killed;
- `modem-m1-run-test.sh` 126, mutants 36/36 caught;
- `modem-m1-dumps-test.sh` 89, mutants 49/49 killed.

**Round 12: the agent runs M1 (Sol 6.2 R7 of round 11; 2026-11-19).** Sol R7 (CHANGES REQUIRED,
S44-S52) checked the mksh syntax of the remote commands and the mocks, and that
`rollback/bright-recovery.tar` holds the `8763860c` image. No kernel or ramdisk rebuild, no
repack. The r8 packs and the `modem-m0-r8` qualification are unchanged. The PC-side wrapper,
dump script and NCM helper changed; none of them is in the pack's `SHA256SUMS`.
- **Owner decision:** the owner types no commands in the attended M1. The agent runs window 1
  (wrapper) and window 2 (dumps). The RUN-SHEET has "M1: agent steps" (exact commands; window 2
  starts at the `capture 720s + reboot recovery` line) and a short "M1: owner, if the phone hangs"
  (S44): a bounded wait; the force restart (Power + Volume Down until black); because sboot keeps
  the recovery flag, Download mode (then Volume Down + Bixby + Power) and Odin3 v3.14.1 with AP =
  `rollback/bright-recovery.tar`, Auto Reboot off; the agent can drive Odin from the PC.
  - Restore by hand uses the full `adb.exe` path with `-s`, checks the partition hash first, and
    rechecks the source before each write.
  - No restorer runs while window 1 runs. An interruption during flash or reboot leaves RECOVERY
    possibly armed until a restorer verifies it (S51).
- **Owner changes, reviewed** (not edited):
  - `run-trial.sh` (S49) records the 4.9 boot id and exits 4 when the trial did not run, 5 when
    the capture failed, each after restoring and verifying RECOVERY.
  - `restore-after-hang.sh` (S52, S44) always names `<SERIAL>`, waits at most 15 min,
    checks the partition first and the source right before its single write.
  - Consistency with `modem-m1-run.sh`: the wrapper verifies RECOVERY on every exit; it now
    reports rc 4 as `M1 DID NOT RUN` and rc 5 as `M1 FAILED`, and its RESULT line carries that
    status, never rc=0.
- **S45:**
  - C1 now uses the literal M1 lines: `discovery (read only): G-CP armed, ...`, `armed (G-CP):
    writes allowed, irq <N>, wakeup`, `--- G-CP ARMED (trial DTB)`.
  - C2 holds only the three barrier records, before CP power. The RADIO node line moved to C17.
  - C16 exempts the defining ONLINE transition.
  - C21 is anchored to PID1's timer, T_td = T_pid1 + 575 s (qualifying M0 r8: launch 36.024 s,
    teardown 577.190 s).
- **S46:** C20 starts at the container launch line, which comes before cbd or rild can run. Any
  fallback hit in any source is a FAIL. C20-K (cbd, kernel records) can be covered through
  `container reaped`. C20-L (rild, logcat) cannot be covered after the last forwarded `L;` frame:
  that tail is lost at the SIGKILL (0.16 s in M0 r8, 0.94 s in r7), and no build-71 capture
  observes it. **Owner decision (option a):** for build-71 that tail is a recorded, bounded
  limitation, not an INCONCLUSIVE. C20-L PASSes if (i) there is no fallback hit anywhere, (ii)
  logcat coverage is otherwise complete per the capture-loss rules from the container launch to the
  last forwarded `L;` frame, and (iii) that frame is within 2.0 s of the teardown (heartbeat
  offset). The verdict records the measured tail; a tail over 2.0 s is INCONCLUSIVE. Rationale:
  the NV guard and the NV reference barrier protect the file independently, and the observed tails
  were 0.16 s (r8) and 0.94 s (r7). Option (b), the vehicle change, stays section 10, item 13.
- **S47:** every checklist item has independent start and end markers. A same-boot verified dump
  may extend kernel coverage beyond the last serial record, up to its own last record. A missing
  C22 marker is INCONCLUSIVE unless the same-boot pstore tail brackets it between the teardown
  record and `reboot: Restarting system`, the last records of M0 r8's tail.
- **S48:** C18 now requires:
  - an actual `mcu_ipc` row in each usable sample;
  - matching boot ids, increasing uptime and a nondecreasing count;
  - every interval between consecutive usable ONLINE samples to count; any one at 1000/s or more
    is a FAIL.
  `modem-m1-dumps.sh` (rom-ram `e0e85a3`) logs these intervals and the invalid pairs.
- **S49:** `modem-m1-run.sh` (rom-ram `bebd124`) accepts only the M0-tested capture: the canonical
  path with sha256 `ca9eeb86`, and no third argument. A frame-name check would accept the names
  in a comment.
- **S50:**
  - window 2 starts at the capture/reboot line;
  - `romram-adb.ps1` bounds every adb call (`-CallTimeoutSec`, default 30 s; kept compatible for
    its other callers), and the dump script also bounds the helper as a whole;
  - `modem-m1-dumps.sh` runs its commands in the background and handles INT/TERM: it stops the
    running command, disconnects only its own endpoint (taken from the helper's output if
    discovery was interrupted), writes the partial summary, and exits 130/143.
- **S52, second half:** `adb root` is sent with `-s <endpoint>`. Because adbd restarts, the binding
  is the identity re-check immediately after it (the same model, the same boot id, 6.12, uid 0),
  not `-t`.
- Tests (section 7):
  - `modem-m1-run-test.sh` 120 checks, mutants 33/33 caught;
  - `modem-m1-dumps-test.sh` 82 checks, mutants 44/44 killed;
  - `romram-adb.ps1` with fake adbs: a hanging call returns `TIMEOUT after 3s`, an answering one
    returns `device`; with no phone it fails closed (rc 1).

**Round 11: M1 procedure and checklist (Sol 6.2 R6 of round 10; 2026-11-19).** Sol R6 (CHANGES
REQUIRED) agreed that a framework restart after ONLINE can be "PASS with findings", that the dump
reads do not consume the serial kmsg cursor, and reproduced the mocked suite (44/44). No kernel or
ramdisk rebuild, no repack. The r8 packs and the `modem-m0-r8` qualification are unchanged. The
M1 wrapper changed; it is not in the pack's `SHA256SUMS`.
- **S37 (blocker):** build-71's PID1 starts the container only after READY, PROBE and START
  (`romram-handshake.h`, `init.c`). The wrapper's default capture `ready-capture-auto.ps1` sends
  READY only, so M1 would never have started.
  - `modem-m1-run.sh` (rom-ram `c49aecf`) now defaults to the M0-tested `romram-capture.ps1` and
    720 s, because M0 r8 reached its return at 635.4 s.
  - It refuses a capture script without the PROBE and START frames, and capture-seconds outside
    700-900.
  - It refuses if `done.flag` is present in the new run folder. `romram-capture.ps1` reads
    `done.flag` next to its `-Out`, which is that folder, and `run-trial.sh` archives an earlier
    one.
  - It exports `ANDROID_SERIAL=<SERIAL>` unconditionally, so that its own adb calls and
    `run-trial.sh`'s cannot reach the trial's NCM adb connected by `modem-m1-dumps.sh`. Before,
    they named no device.
- **S38 (blocker):** NV coverage now runs from T_nv0, the first cbd kmsg record or the first
  RIL-daemon logcat frame, through the teardown. Where coverage is unproven, the NV item is
  INCONCLUSIVE. The scan includes every `m1-adb*` series and the same-boot pstore tail. The pstore
  tail holds kernel shutdown records and cannot establish logcat coverage. cbd logs into kmsg, so
  its NV strings are kernel records.
- **S39:** fixed by the owner in `run-trial.sh` and `restore-after-hang.sh`, the preflight and the
  restore-source hash. They were checked against `modem-m1-run.sh`; the only conflict, the
  wrapper's unpinned adb calls, is fixed above. The RUN-SHEET restore-by-hand commands are now
  pinned with `-s <SERIAL>`.
- **S40:** the capture-loss rules now:
  - bracket both ends of each interval with independent markers;
  - check internal gaps (kmsg sequence numbers; the mirrored `alive` heartbeats for logcat) and
    frame validity;
  - treat unassignable loss as uncertainty;
  - use `cache_dropped` only as a lead, because build-71's `romram-cache.h` also counts evicted
    bytes that were already sent;
  - fill only kernel sequence gaps from verified same-boot dumps.
- **S41:** one authoritative checklist, C1-C23 in the RUN-SHEET "M1: verdict", with the evidence
  source and interval of every item. It includes the xmit_bin stages, the 1 s and 15 s timing
  bounds, cbd's `NV validation done`, two usable samples for the interrupt rate, the scheduled
  teardown, and the ordered same-boot CP stop. Section 9 "M1" now points to it. The decision
  order is confirmed failure, then observed unmet requirement, then insufficient evidence, then
  PASS. A missing final RESULT line means RECOVERY is possibly armed.
- **S42:** `modem-m1-dumps.sh` (rom-ram `5ed6149`):
  - connects through `romram-adb.ps1` without `-Root`;
  - checks the M1 DTB `/model`, the 6.12 kernel and the boot id before `adb root`, and sends
    `adb root` only when needed;
  - re-checks model, boot id, kernel and uid inside every remote command before reading anything
    (`@m1d skipped` otherwise);
  - counts a sample as usable only with a readable `modem_state` and interrupt rows, and logs the
    mcu_ipc rate.
  The mocked trial now executes the real remote commands, so the kernel, boot, uid and model
  change cases prove the read was skipped. The already-root case and the helper call without
  `-Root` are covered.
- **S43:** the script has separate discovery (600 s) and collection (900 s from the first sample)
  budgets, and its waits are capped to the remaining time.
- Tests (section 7):
  - `modem-m1-run-test.sh` 112 checks, `modem-m1-run-mutants.sh` 31/31;
  - `modem-m1-dumps-test.sh` 69 checks, `modem-m1-dumps-mutants.sh` 35/35 killed;
  - with the real `romram-adb.ps1` and no trial phone, the dump script refuses with rc 1 and
    issues no adb command.

**Round 10: the M1 verdict simplified (Sol 6.2 R5 of round 9; 2026-11-19).** Sol R5 found no
driver code issue; its four blockers and two should-fix items were all in the automated telephony
judging and the capture procedure. The owner chose to simplify instead of iterating. Rules and a PC
script only: no kernel or ramdisk rebuild, no repack. The r8 packs (`modem-m0-r8` `d8aca0f2`,
`modem-m1-r8` `e1929131`; Image `57b67241`, build-70/71) stay valid, and the `modem-m0-r8` run
(warm PASS, NV guard valid) still qualifies M1.
- **M1 PASS/FAIL** is decided only by what the kernel and the vehicle prove (section 9 M1, RUN-SHEET
  "M1: verdict"):
  - the gates and the NV reference barrier, NV guard and reference not FAIL (#15);
  - CP boot to ONLINE (#2-#13);
  - stability from ONLINE through the teardown (#14);
  - the NV watch start line and a recent poll, plus a scan of all evidence through the teardown,
    including the kernel records recovered by the kmsg dumps (S36, #16);
  - the CP stop lines (#17).
  A confirmed independent failure still decides first.
- **Telephony is recorded, not judged automatically** (RUN-SHEET "M1: recorded observations"):
  - framework restarts after ONLINE, recorded prominently;
  - radio availability per phone;
  - the populated slot, from positive SIM-presence evidence tied to a phone id and independent of
    radio availability (S31);
  - the ALLOW_DATA storm and its settling. The success reply has one or more blanks before the
    phone tag (`ALLOW_DATA +\[PHONE<n>\]`, S32). Replies are paired with requests in time order per
    phone and process, because RIL serials wrap modulo 10,000 (S35).
  These observations cannot make M1 a PASS; any finding makes it "PASS with findings" for the
  owner's review. The round-9 decision table is deleted: the 60 s deadline, the settling allowance
  and the storm thresholds no longer decide PASS or FAIL. Precedence rule 3 for M1 changed to
  match: a framework restart after ONLINE is a finding, no longer INCONCLUSIVE on its own.
- **Capture loss (S33):** each check is judged over its own interval. That check alone is
  INCONCLUSIVE, unless the kmsg dumps hold every missing kernel record, when any of these holds:
  - the heartbeat's `cache_dropped` increases after the interval starts. The cache drops its oldest
    unsent bytes, so an interval's frames can be lost later than the interval;
  - a malformed or spliced frame lies in the interval;
  - coverage is missing: a kmsg sequence gap, or an `L;` gap over 30 s.
- **S34, the dumps pinned to the trial's transport.** The round-9 loop (`adb shell "su -c 'timeout 3
  cat /dev/kmsg'"`) named no device. With `ANDROID_SERIAL=<SERIAL>`, which `run-trial.sh`
  exports for the M1 run, it could address the 4.9 phone or fail with "more than one device". It also
  depended on `su`, which the trial system is not known to provide (the vehicle gives root through
  `adb root`, ADB_ROOT=1).
  The new `modem-m1-dumps.sh` (rom-ram `f4e9a97`; `8169037` cuts its process starts per iteration,
  which cost about 0.1 s each under Git Bash; beside the pack):
  - connects only through `romram-adb.ps1 -Root`;
  - accepts only the NCM endpoints `[fe80::1%<if>]:5555` and `169.254.42.1:5555`, and refuses the USB
    serial;
  - checks `uname -r` 6.12 and uid 0 before the first dump and again in the output of every command;
  - dumps the kernel ring and samples `modem_state` and the mailbox interrupts every 15-50 s;
  - logs each dump's sequence range and `cache_dropped`/`kmsg_lost`, with WARN lines for an
    increase or a coverage gap;
  - stops when the trial disconnects;
  - keeps stdout and every command's status in `<run dir>\m1-adb\`.
  Tests are in section 7. With the real helper and no trial phone, it refuses with rc 1 and issues
  no adb command.

**M0 r8 hardware run and round 9 (2026-11-19).** `modem-m0-r8` (`d8aca0f2`) ran unattended
(06:25-06:38). Nothing was powered or written. **Warm PASS** against the r8 RUN-SHEET M0 verdict,
every line found in the serial kmsg stream:
- Common requirements: both reservation lines; both window summaries with the exact values;
  `CP_CTRL_NS` 0x002016a2 / `CP_CTRL_S` 0x00000000 status 0; RESET_SEQUENCER_STATUS 0, CP_STAT 0x1;
  `cal_cp_status ... = 0`, GICD bit 28 0; the mailbox snapshot (all 0) and `mailbox writes refused
  so far: 0`; the EFS copy line (hash recorded, 36.7 s); `efs-ro list: 24 files match ... (2 live
  calibration files ...)` then `kernel cal fed 2 of 2`; `modem-m0-probe: PASS 41` and the 28-byte
  CP_UPLOAD line (63.2 s); `modem-check[boot]` PASS (64.9 s) and `[late]` PASS (364.3 s) with every
  sub-line (OFFLINE, 8 rmnet, RADIO absent, EROFS on both aliases, `NV fallback lines ...: 0`);
  517 `umts_boot0 opened, no INIT_END` lines (451 RADIO open failures), no INIT_END; every modem
  line by pid; no SError, kernel abort/oops or panic; no CP init/SMC write/AP2CP_CFG line; six
  `refused: G-CP closed`, two debug-LOW refusals and the boot0 write refusal, all from the probe.
- Warm sequence complete: `verification: PASS!`, `version byte 0x30`, the five bins as 4.9,
  `... CP memory map table found (warm)`.
- NV guard `passes (valid)`. One `sys.boot_completed` action; no F1 (no overflow, no
  `Runtime aborting`, no zygote exit), although the storm was the largest yet (53,079 + 49,377
  failed ALLOW_DATA replies on `[PHONE0]` + `[PHONE1]`): F1 does not follow the storm's size alone.
- The serial kmsg stream lost records in 12 sequence gaps: 6 at 0.2 s and 6 at 5.6 s (no
  required line missing), and about 1,700 between 495 s and 546 s (after `modem-check[late]`).
  The logcat kernel buffer covers only part of that interval (logd keeps fewer kernel lines). The
  `alive` heartbeat continued to 573.0 s and the teardown came at 577.2 s, so no panic or SError
  hides there; a non-fatal oops would (panic_on_oops is off): an unobserved interval, recorded.
- **This run qualifies M1** under the round-8 rules (and the round-9 M0 kmsg-loss rule).

Sol 6.2 R4 of round 8 (CHANGES REQUIRED; no driver findings; it verified S19, S23, S24 and the r7
F1 signature), fixed in the RUN-SHEET only (no rebuild, no repack; the r8 packs stay valid):
- **S25 (blocker):** the real Android 16 RILJ lines, verified on the r7 and r8 captures (counts
  r7 / r8):
  - radio state `RILJ    : \[UNSL\]< UNSOL_RESPONSE_RADIO_STATE_CHANGED radioStateChanged:
    ([012]) \[PHONE([01])\]` (0 OFF, 1 ON, 2 UNAVAILABLE): value 2 only, PHONE0 35 / 30, PHONE1
    35 / 32;
  - ALLOW_DATA requests `RILJ    : \[([0-9]+)\]> ALLOW_DATA allowed = (true|false) \[PHONE([01])\]`:
    PHONE0 45,408 / 53,096, PHONE1 41,211 / 49,400;
  - failed replies `RILJ    : \[([0-9]+)\]< ALLOW_DATA error ([0-9]+) \[PHONE([01])\]` (all
    `error 1` = RADIO_NOT_AVAILABLE): PHONE0 45,379 / 53,079, PHONE1 41,187 / 49,377;
  - success replies `RILJ    : \[([0-9]+)\]< ALLOW_DATA \[PHONE([01])\]`: 0 / 0 (form not yet seen);
  - each request is counted once, from the phone-tagged RILJ reply; the untagged `RilRequest: ...
    RADIO_NOT_AVAILABLE` duplicates (86,623 / 102,496) and the vendor `RILC ...
    radioStateChangedInd: radioState 1` lines (70 in r7, while RILJ says 2) are not used.
- **S26 (blocker):** per-slot rules. Mapping evidence (r7, r8): `PhoneFactory: Creating Phone
  phoneId = 0` and `= 1`; `UiccController: Adjusting numPhysicalSlots for firstApiLevel = 27 based
  on mCis.length` (no slot-mapping HAL: slot index = phoneId = `[PHONE<n>]`); `ImsStack: [s0]` /
  `[s1]` and `SlotState :: slotId=0|1`. M0 cannot show the populated slot: both report
  `cardState=INVALID` / `simState=ABSENT` without a CP. Expected (D11, tray slot 1) `[PHONE0]`; M1
  identifies the populated slot from its own `ImsStack [s<n>] SIM: updateSimState` / `SlotState`
  lines and needs exactly one. Availability and return-to-UNAVAILABLE are judged on the populated
  slot; the empty slot's failures are recorded, and a sustained storm there (10 or more failed
  replies in any 60 s window after the settling allowance) is INCONCLUSIVE; the 5 s allowance
  applies to replies only (a `radioStateChanged: 2` of the populated slot inside it counts).
- **S27:** confirmed independent FAIL lines decide first; the 60 s deadline is judged only with
  usable evidence over that interval; RIL symptoms in the recovery of a framework restart are
  INCONCLUSIVE; the r7 abort counts as the M0 F1 finding although the teardown came before the
  zygote exited.
- **S28:** uptime-to-wall conversion through the `crownlte-diag: alive elapsed_ms=<n>` heartbeat
  (kmsg every 15 s, mirrored by logd): r7 39 pairs, offset 38121.873-38121.874 s (spread 1 ms;
  teardown at uptime 577.192 s = 10:44:59.065, the last logcat frame 0.94 s before); r8 35 pairs,
  41136.882-41136.883 s. A spread over 100 ms (clock step) or capture loss in the decision window
  (kmsg sequence gaps not filled by the M1 kmsg dumps every 50 s, spliced frames with RIL text, a
  sorted logcat gap over 30 s) is INCONCLUSIVE. The r7 largest sorted gap is 8.0 s (10:35:31, boot;
  Sol: 8.03 s), not the 27.7 s stated in round 8. 60 s is a trial deadline and T_avail + 5 s a
  settling allowance, neither validated by the 4.9 INIT_END timing or the M0 reply sample; late
  failures are classified by their request timestamps.
- **S29:** the verdict scans the capture tail after the last NV poll for the NV fallback strings;
  the polls are recent-liveness evidence. No script change.
- **S30:** the live-calibration selection in PID1 reads K lines with `sscanf("K %255s %31s")`,
  which ignores a trailing token, while the importer rejects such a line; a canonical K line with
  a trailing token would get the exemption without being imported. Resolved without a ramdisk
  change, equally safe for the shipped packs: the K lines are build-time output (gen_payload.py
  accepts only three tokens and one slot per file), the packed list is fixed by the ramdisk hash,
  and `modem-vehicle-check.py` now asserts on the built ramdisks that every packed K line is
  exactly `K <path> <slot>` with one slot per path (build-70/71 pass; a scratch copy with a trailing
  token fails). The strict line-bounded parse in `romram.h` is recorded for the next vehicle
  rebuild (section 10, item 12).
- Qualification: **the `modem-m0-r8` run above qualifies M1**; the r8 packs stay current.

**M0 r7 hardware run and fix round 8 (2026-11-19).** `modem-m0-r7` (`eccba0fd`) ran unattended
(05:35-05:47). Nothing was powered or written. **Warm PASS** against the r7 RUN-SHEET M0 verdict:
- Common requirements: both reservation lines; both window summaries with the exact values;
  `CP_CTRL_NS` 0x002016a2 / `CP_CTRL_S` 0x00000000 status 0; RESET_SEQUENCER_STATUS 0, CP_STAT 0x1;
  the mailbox snapshot (all 0) and `mailbox writes refused so far: 0`; the EFS copy line (hash
  recorded, 18.8 s); `efs-ro list: 24 files match ... (2 live calibration files ...)` then `kernel
  cal fed 2 of 2`; `modem-check[boot]` PASS (47.0 s) and `[late]` PASS (346.2 s) with every
  sub-line (OFFLINE, 8 rmnet, RADIO absent, EROFS on both aliases, `NV fallback lines ...: 0`);
  `modem-m0-probe: PASS 41` and the 28-byte CP_UPLOAD line; 585 `umts_boot0 opened, no INIT_END`
  lines (512 RADIO open failures), no INIT_END; every modem line by pid; no SError, no kernel
  abort, no CP init/SMC write/AP2CP_CFG line. Six `refused: G-CP closed` and two debug-LOW
  refusals plus the boot0 write refusal, all from the probe at 45.0 s.
- Warm sequence complete (`verification: PASS!`, `version byte 0x30`, five bins as 4.9, `... found
  (warm)`). Four lines (`found (warm)`, `CP_STAT`, `mailbox writes refused so far: 0`, `--- G-CP
  closed, read-only discovery (M0)`) are only in the logcat kernel buffer (10:35:22.134); the serial
  kmsg stream lost them, as in r6.
- NV guard `passes (valid)`. The checks and the probe ran once (one `sys.boot_completed` action).
- **F1 again**, later: `weak global reference table overflow (max=51200)` at 10:44:55.4 (16,714
  live `BinderProxy` lambdas), `Runtime aborting` on `binder:593_13` in
  `PowerManagerService.addFrozenStateChangeCallbacksLocked`, about 2.7 s before the teardown
  (577.2 s); crash_dump was still running, so no zygote exit. 86,624 failed `ALLOW_DATA` replies
  (fewer than r6's 97,808), so the overflow depends on more than the storm's size; F1 is expected
  in most 600 s M0 runs. A recorded finding (precedence rule 2); the verdict is PASS. This PASS does
  not qualify M1: round 8 changed the kernel.

Sol 6.2 R3 of round 7 (CHANGES REQUIRED; it verified S10, S12, S14, S15, S17, S18; S11/S13/S16
fine for the shipped configuration; the once-per-boot markers sound), fixed:
- **S19 (blocker):** one M1 qualification, the same in the RUN-SHEET M0 verdict and the M1
  preflight and here: a **warm PASS of `modem-m0-r8`** with `modem: NV guard (M0, log only):
  nv_data.bin passes rild's NV check (valid)`. Because the kernel changed for S24, no r7 run counts.
- **S20:** precedence, the same in both documents. 1. A confirmed independent failure (any FAIL
  line: kernel abort/oops, SError, kernel panic, CP_FAIL/WDOG/CRASH, CP init/stop failure, NV
  guard/reference FAIL, a check or probe FAIL) makes the run a FAIL. 2. Otherwise, in M0, exact F1
  is a recorded finding, and any other system_server/zygote restart is INCONCLUSIVE. 3. Otherwise,
  in M1, any system_server/zygote restart after ONLINE is INCONCLUSIVE. "Abort" in the stability and
  FAIL rules means a kernel abort.
- **S21:** M1 needs timestamped telephony evidence from ONLINE to the teardown, from the serial
  capture's `L;` frames (logcat all buffers with wall-clock times; checked on the r6/r7 captures:
  175,306 `RILJ` lines in r7, the kernel buffer's `mif :` lines on the same clock):
  T_online = the kernel-buffer copy of the ONLINE line; T_avail = the first `radioState=0|1`,
  required within 60 s (4.9 sends INIT_END about 0.1 s after ONLINE); `ALLOW_DATA ...
  RADIO_NOT_AVAILABLE` replies up to T_avail + 5 s are in flight and not counted (r7: request/reply
  0.3 ms mean, 2 ms max over 200 pairs); after that one such reply is INCONCLUSIVE, two or more or a
  `radioState=2` is a FAIL; no T_avail within 60 s is a FAIL; a capture gap over 30 s, a missing
  kernel-buffer ONLINE line or no `RILJ` after ONLINE is INCONCLUSIVE.
- **S22:** the M1 NV watch polls every 30 s until the namespace teardown kills it (it used to stop
  after 18 polls, about 572 s, before the 575 s teardown) and logs `nv poll <n>: NV fallback lines
  0` each time; a PASS needs the start line and a poll within 60 s before the teardown.
- **S23:** the content-hash exemption needs every K line naming the file to target its own slot
  (gyro_cal_data fed to its slot and to calibration_data loses it, either order: 2 new fixture
  cases); gen_payload.py also refuses a file fed to two slots at build time.
- **S24:** DL zero-copy rings need at least 2 slots (a 0-slot ring would make a zero-size
  kfifo_alloc at INIT_START; a one-slot circular queue holds nothing). The phone's multipdp DL has
  2048.
- New packs `modem-m0-r8` and `modem-m1-r8` (section 8); r7 superseded.

**M0 r6 hardware run and fix round 7 (2026-11-19).** `modem-m0-r6` (`3b432419`) ran unattended
(04:37-04:48). Nothing was powered or written. **Warm PASS** against the r6 RUN-SHEET M0 verdict:
- Common requirements: both reservation lines; both window summaries with the exact values;
  `CP_CTRL_NS` 0x002016a2 / `CP_CTRL_S` 0x00000000 status 0; RESET_SEQUENCER_STATUS 0 and CP_STAT
  0x1; the mailbox snapshot (all 0, 0 writes refused); the EFS copy line; `efs-ro list: 24 files
  match ... (sha ok; 2 live calibration files ...)` then `kernel cal fed 2 of 2`; `modem-check[boot]`
  PASS (33.1 s) and `[late]` PASS (332.5 s) with every sub-line (OFFLINE, 8 rmnet, RADIO absent,
  EROFS on both aliases, `NV fallback lines ...: 0`); `modem-m0-probe: PASS 41` and the 28-byte
  CP_UPLOAD line; cbd's `umts_boot0 opened, no INIT_END` lines (520 RADIO open failures), no INIT_END;
  every modem line by pid; no SError, no CP init/SMC write/AP2CP_CFG line.
- Warm sequence complete: `verification: PASS!`, `version byte 0x30`, `bin_count: 5`, the five bins
  as 4.9, and the discovery line `... CP memory map table found (warm)`. That line and `CP_STAT =
  0x00000001` were missing from the serial kmsg stream (kmsg seq 740-742 lost between the serial
  reader and the stream) and are in the logcat kernel buffer (09:36:15.136); any capture counts.
- NV guard `passes (valid)`. Six `refused: G-CP closed` and two debug-LOW refusals, all from the
  probe, before the restart.
- **Finding F1:** system_server aborted at about 555 s, after `modem-check[late]`:
  - `F system_server: java_vm_ext.cc:766] JNI ERROR (app bug): weak global reference table overflow
    (max=51200)`, top entry `android.os.BinderProxy$$ExternalSyntheticLambda0` (10,599 live), then
    `runtime.cc:714] Runtime aborting...` on binder thread `binder:577_12`, whose stack is
    `JavaVMExt::AddWeakGlobalRef` <- `BinderProxy.addFrozenStateChangeCallbackNative` <-
    `PowerManagerService.addFrozenStateChangeCallbacksLocked` <- `acquireWakeLockInternal` <-
    `IPowerManager.acquireWakeLock`; then `Exit zygote because system server (pid 577) has
    terminated`.
  - The load behind it: with the CP never powered rild reports `radioState=2` (unavailable), and
    telephony's PhoneSwitcher retries `ALLOW_DATA` without pause; every reply is
    `RADIO_NOT_AVAILABLE` (r6 97,808 failures, r5 82,574). Its RIL lines are 7,000-47,000 a minute,
    by far the largest source in both runs (audio port-cache churn is about 590 a minute in each,
    equal in r5 and r6). Each RIL request takes a wakelock, and Android 16's PowerManagerService
    adds a frozen-state callback (one JNI weak global) per acquisition. r6's storm was about 15 %
    larger than r5's (195,537 vs 165,087 `ALLOW_DATA` lines), and r6 overflowed at about 555 s
    while r5 ended before.
  - Not the modem driver (the abort is in Java on the AP; no kernel modem line changed, no SError)
    and not the RAM vehicle's audio/camera noise (equal in both runs, not in the abort path). It is
    the telephony framework's reaction to a radio M0 keeps unavailable by design. The calling
    process of the overflowing `acquireWakeLock` is not in the dump; the attribution to the RIL
    wakelocks rests on the volume above.
  - The framework then set `sys.boot_completed=1` again, and init re-ran the action that starts
    `modem-check` boot/late and `modem-m0-probe` (second `PASS` lines at 572-574 s, before the
    575 s teardown). Round 7 makes them run once per boot (below); the verdict uses the first
    occurrences.
  - RUN-SHEET rules (as refined in round 8, S20): a confirmed independent FAIL line wins; otherwise
    in M0 this exact signature is a recorded finding and any other restart in M0 is INCONCLUSIVE;
    otherwise in M1 any system_server or zygote restart after ONLINE is INCONCLUSIVE. In M1 the
    radio is available after ONLINE, so the storm must stop (round 8 S21 rules).

Sol 6.2 R2 of round 6 (CHANGES REQUIRED; it verified S1-S5, S8, S9: the 4.9 legacy layouts total
exactly 0x400000, the shipped SBD layout needs 0x414000, the host map test uses the production
decoder), fixed:
- **S10:** M0 #11 requires the read-only copy line and records the hash per run; no cross-boot
  comparison (4.9 rewrites EFS whenever it runs). Same in the RUN-SHEET.
- **S11:** M1 #14: this pack's 600 s timer starts at PID1 and the container is torn down at 575 s,
  so "10 min after ONLINE" cannot be met. The criterion is stability from ONLINE through the
  scheduled return: no CP_FAIL/WDOG/CRASH/SError/state change until the teardown line, ONLINE in
  the 5-min sample and in `modem-check[late]`, no framework restart (F1 rule), and the CP stop at
  the return. Same wording in the RUN-SHEET.
- **S12:** MODEM builds without EFS_RO_DIR stopped at the vehicle host test (the copy-check
  fixture was only passed with the efs-ro list). The fixture is now created for every MODEM build
  and passed last; a scratch `MODEM=m0` build without EFS_RO_DIR passes (`d9c5897a`, removed).
- **S13:** the content-hash exemption covers only `FactoryApp/gyro_cal_data` -> `gyro_cal_data`
  and `FactoryApp/baro_delta` -> `baro_delta`; any other K entry keeps full sha256 verification.
- **S14:** a reservation must be whole pages with an end that does not wrap before the
  linear-map scan; probe names a misaligned `modem_if`.
- **S15:** explicit seen flags as the duplicate sentinels; `init_ctrl_tables()` stops before
  indexing `id2ch[]`/`link_attr[]` past `MAX_LINK_CHANNELS` (the count it returns makes
  `sbd_layout_check()` refuse the link, and a refused table keeps no channels).
- **S16:** `sbd_layout_check()` refuses ring lengths and buffer sizes above 16 bits (the CP's ring
  descriptor fields) and DL zero-copy rings whose slots cannot hold the 8-byte ZMB offset posted at
  INIT_START (the phone's multipdp DL is 2048 x 8 bytes).
- **S17:** the gate and framing mutation runners count a mutant only on the test's own failure.
- **S18:** `shm_check_windows()` requires ZMB to start where IPC ends (64-bit sum): the zero-copy
  offsets are IPC-window offsets continuing into ZMB. The phone (0x08000000 + 0x00500000 =
  0x08500000) and the DT fallback satisfy it.
- **F1 follow-up:** `modem-check.sh` (every stage, the M1 NV watch included) and `modem-m0-probe`
  run once per boot (a marker directory in the RAM `/dev`); a second start logs `already ran in
  this boot: second start skipped (framework restart)`.
- New packs `modem-m0-r7` and `modem-m1-r7` (section 8); r6 superseded. (The M1 qualification is
  now a warm `modem-m0-r8` PASS: round 8, S19.)

**M0 r5 hardware run and fix round 6 (2026-11-19).** `modem-m0-r5` (`81152619`) ran unattended
(03:24-03:37). Nothing was powered or written. Judged line by line against section 9:
- PASS: #1 and #2 with every value (warm MEM0, `version byte 0x30`, the five bins, both summary
  lines); #3 (irq 84 not requested); #4; #5 (`ds_detect 1, board_rev 28, ... found (warm)`); #6
  (CP_STAT 0x1, RESET_SEQUENCER_STATUS 0, PMU 0x280 0x00010000, 0x284 0); #7 (`CP_CTRL_NS`
  0x002016a2, `CP_CTRL_S` 0x00000000, both status 0); #8 (cal_cp_status 0, GICD bit 28 0); #9 (all
  mailbox registers 0, 0 writes refused); #10; #11; #13 and #19 (`modem-check[boot]`/`[late]` PASS,
  every sub-line); #14 (`PASS 41`, CP_UPLOAD 28 bytes, not logged); #15 (six `refused: G-CP closed`
  lines and two debug-LOW refusals, all from the probe; no SECURITY_REQ/CP init/SMC write line);
  #16 (cbd: `BIN(.../RADIO) open fail`, about 510 attempts, restarts; no boot ioctl); #18 (no SError,
  no `Unable to handle`); #20 (NV guard `passes (valid)`); #21 (every modem line by pid, no text).
- #12 FAIL (finding): `efs-ro: list line 25 rejected errno=74 (check)` after 19 files. Line 25 is
  `F FactoryApp/gyro_cal_data root system 0600 25`. 4.9's sensor hub driver rewrites that file in
  place at runtime, keeping its size, owner and mode: bytes 0-11 on `MSG2AP_INST_GYRO_CAL`
  (`save_gyro_caldata`, K49 `drivers/sensorhub/brcm/factory/gyro_lsm6dsl.c:125-133`), bytes 12-24 on
  `MSG2AP_INST_MAG_CAL` (`save_magnetic_cal_param_to_nvm`, `magnetic_common.c:939-952`;
  `ssp_data.c:798-813`, AKM magnetometer, 13 bytes). The list's sha256 (EFS image of 2026-11-05) is
  stale by design. The calibration import nevertheless fed both files (S4).
- #17 as written cannot appear in M0: rild opens `umts_ipc0` only after a CP boot; only cbd's
  `umts_boot0 opened, no INIT_END (G-CP closed)` lines appear. The rule (no INIT_END) holds; #17 is
  corrected below.
- Seen for M1: rild logs `nv::InitNvOffset: can't open a phone image from (/dev/mbin0)`. On 4.9
  `/dev/mbin0` is `init.baseband.rc`'s symlink to `by-name/RADIO`; in M1 it reaches the read-only
  RADIO RAM copy (0440 root:radio), so rild can read it and cannot write it.

Sol R1 of round 5 (CHANGES REQUIRED) and the r5 finding, fixed:
- **S1 (blocker):** probe accepted any non-zero IPC window that fit `modem_if`; a retained table
  with a small IPC window would have let `INIT_START` clear the fixed SBD descriptor region and
  bump-allocate rings past the IPC mapping, and the legacy IPC map assumes 4 MiB. Now:
  - `shm_check_windows()` refuses an IPC window below `SHM_MAP_IPC_MIN_SIZE` (4 MiB, equal to
    `SHM_IPC_LEGACY_MAP_SIZE` and to `sizeof(struct shmem_4mb_phys_map)`, both checked at build time);
  - link creation refuses such a window before mapping it;
  - `sbd_layout_check()` computes the whole SBD layout in 64 bits and refuses it at probe and again
    before `init_sbd_link()` writes anything;
  - `desc_alloc()`/`buff_alloc()` return NULL past their region or the window.
  The phone's rings need 0x4A4000 of the 5 MiB window; they would not fit 4 MiB, which the SBD check
  catches on its own.
- **S2:** the RUN-SHEET M0 verdict now spells out the common requirements and the two log sequences
  (warm, cold), says only a warm PASS qualifies for M1, and adds INCONCLUSIVE for a run that misses
  a required line without a FAIL.
- **S3:** the MEM decoder (`shm_mem_table_id`, equal to 4.9's `ntohl` + `strncmp`), the extraction
  (`shm_map_windows`) and the window check are in `shm_ipc_map.h` and run in the host test: warm MEM0
  as observed (fixture fixed to the stored `0x4d454d00`; round 5's `0x4d454d30` decodes to 0x60), the
  cold DT fallback, a valid table whose derived VPA window leaves `modem_if`.
- **S4:** the calibration import runs only after a passing list check, which verified the K
  files' own entries.
- **The line-25 finding:** the copy check compares the K-fed calibration files (gyro_cal_data,
  baro_delta) by type, owner, group, mode and size, not content; every other file in full. It now
  names every rejected entry with a reason class (missing, type, owner/group, mode, size, content)
  before it fails.
- **S5:** a second `exynos,modem_if` node refuses the probe; a second `exynos,cp_ram_logging` node
  leaves neither usable for the LOG bin; both reservations must be absent from the linear map in
  effect (`pfn_is_map_memory()` over every page), not only no-map in DT. `SEC_MODEM_SS310AP` now
  depends on ARM64.
- **S8:** the mutation runners count a mutant only if it builds and the test then fails its checks.
- **S9:** the vehicle host test checks the copy check on its own fixture, not the build's manifest.
- **Accepted nits, not changed:** S6 (32-bit offsets: a DT layout above 4 GiB or wrapping 32 bits
  is not possible with this phone's reservations; `shm_range_in` works in 64 bits, the 32-bit
  contiguity sum is 4.9's and kept) and S7 (the port derives the VSS and VPA starts from cp_size
  and the sizes, as 4.9, instead of the VSS/VPA bin addresses; the host test checks they are equal
  for the observed table).
- New packs `modem-m0-r6` and `modem-m1-r6` (section 8); r5 superseded. (At the time M1
  needed a warm `modem-m0-r6` PASS; superseded: the qualification is now a warm `modem-m0-r8` PASS,
  round 8, S19.)

## 1. Commits

| Repo | Commit | Subject |
|---|---|---|
| kernel | `1af7d0184` | soc: samsung: cal-if: CP_CTRL read through EL3, no PMUCAL table drift |
| kernel | `eb036598a` | misc: modem_v1, mcu_ipc: forward-port the 4.9 SS310AP modem interface |
| kernel | `8b92dcac8` | arm64: dts: exynos: crownlte: modem nodes and the M0/M1 trial DTBs |
| kernel | `9e56c5b06` | crownlte: modem host tests: gate state machine, SIPC5 framing, user ABI |
| kernel | `676274500` | Documentation: crownlte: modem-1.md (round 0) |
| kernel | `ce9bd273c` | soc: samsung: cal-if: return CP_CTRL SMC errors from the CP sequences (R1 S4) |
| kernel | `b7d4ca871` | misc: modem_v1, mcu_ipc: fix round 1 (Sol R1 S1-S4) |
| kernel | `9ca9c9173` | crownlte: modem host tests: CP-failed gate states, print-taint check (R1) |
| kernel | `7fe05fecb` | Documentation: crownlte: modem-1.md fix round 1 |
| kernel | `111ef3ceb` | misc: modem_v1: log the TGID, not the task name (R2 S1) |
| kernel | `e337bfc3f` | misc: modem_v1: confirmed and failed CP stops in the gate (R2 S8, S9) |
| kernel | (this file) | Documentation: crownlte: modem-1.md fix round 2 |
| rom-ram/src | `b364669` (branch `modem-m0m1`, worktree `/mnt/ssd/modem1-romram`, from build-41's `04d7074`) | romram: MODEM=m0\|m1, whole-EFS and RADIO read-only RAM copies |
| rom-ram/src | `2bc72db` | RUN-SHEET: modem M0 (unattended) and M1 |
| rom-ram/src | `4eed98b` | romram: modem fix round 1: NV guard, modem-check stage asserts and EROFS (R1 S5) |
| rom-ram/src | `7e7b476` | RUN-SHEET: modem fix round 1 |
| rom-ram/src | `1712210` | romram: modem fix round 2: NV reference barrier, blind-capture checks (R2 S6, S7) |
| rom-ram/src | `01a9fc0` | RUN-SHEET: modem fix round 2 |
| kernel | `76285a09e` | Documentation: crownlte: modem-1.md fix round 2 |
| rom-ram/src | `6fe4f22` | modem-m1-run.sh: RECOVERY verified on every exit (R3 S10), and the RUN-SHEET |
| kernel | `25135f956` | Documentation: crownlte: modem-1.md fix round 3 |
| rom-ram/src | `93e0189` | modem-m1-run.sh: "not armed" only after a verification (R4 S11), and the RUN-SHEET |
| kernel | `bc290fddc` | Documentation: crownlte: modem-1.md fix round 4 |
| kernel | `860adf485` | misc: mcu_ipc: shm_ipc: accept the LOG bin in the cp_ram_logging reservation (M0 HW) |
| kernel | `51a36ee71` | arm64: dts: exynos: crownlte: modem: cp_ram_logging compatible (M0 HW) |
| kernel | `7ad610baa` | crownlte: modem host tests: CP memory map check (M0 HW) |
| rom-ram/src | `0fba66e` | romram: modem: efs-ro list check against the phone's EFS root (M0 HW) |
| rom-ram/src | `ccff487` | RUN-SHEET: modem M0 hardware run and round 5 packs |
| kernel | `2c04e6f48` | Documentation: crownlte: modem-1.md fix round 5 (M0 HW) |
| kernel | `e4a9ea8a7` | misc: mcu_ipc: shm_ipc: shared window checks, 4 MiB IPC minimum, single no-map reservations (R6) |
| kernel | `c413e2679` | misc: modem_v1: the IPC window must hold the legacy map and the SBD layout (R6) |
| kernel | `b34f9b49e` | crownlte: modem host tests: production decoder and windows, SBD layout, strict mutants (R6) |
| rom-ram/src | `2c06822` | romram: modem: live calibration in the EFS copy check, import only after a pass (R6) |
| rom-ram/src | `43007fa` | RUN-SHEET: modem M0 r5 result and round 6 packs |
| kernel | `6865b31cf` | Documentation: crownlte: modem-1.md fix round 6 |
| kernel | `7b5fcc342` | misc: mcu_ipc, modem_v1: ZMB after IPC, whole-page reservations, u16 and zero-copy ring limits (R7) |
| kernel | `7fa4ca6f0` | crownlte: modem host tests: ZMB after IPC, ring limits, strict gate/framing mutants (R7) |
| rom-ram/src | `e4ce623` | romram: modem: exact live pairs, fixture without EFS_RO_DIR, checks once per boot (R7) |
| rom-ram/src | `5f19c28` | RUN-SHEET: modem M0 r6 result, F1, round 7 packs |
| kernel | `0aedeea6e` | Documentation: crownlte: modem-1.md fix round 7 |
| kernel | `bcc34d087` | misc: modem_v1: zero-copy DL rings need at least 2 slots (R8) |
| rom-ram/src | `fd71519` | romram: modem: NV watch until the teardown, canonical-slot rule (R8) |
| rom-ram/src | `c0676e4` | RUN-SHEET: modem M0 r7 result, round 8 rules and packs |
| kernel | `a28582ab1` | Documentation: crownlte: modem-1.md fix round 8 |
| rom-ram/src | `f71d66b` | modem-vehicle-check: packed K lines exactly three tokens (R9 S30) |
| rom-ram/src | `d51ec84` | RUN-SHEET: modem M0 r8 result, round 9 verdict rules |
| kernel | `1a842ccdf` | Documentation: crownlte: modem-1.md round 9 |
| rom-ram/src | `f4e9a97` | modem-m1-dumps.sh: M1 kmsg dumps pinned to the trial's NCM adb (R10 S34) |
| rom-ram/src | `86d130b` | RUN-SHEET: modem M1 verdict simplified (round 10, no repack) |
| kernel | `37dfea238` | Documentation: crownlte: modem-1.md round 10 |
| rom-ram/src | `8169037` | modem-m1-dumps.sh: few processes per iteration, fast mocked test (R10) |
| kernel | `87beaa376` | Documentation: crownlte: modem-1.md round 10, dump script rework |
| rom-ram/src | `c49aecf` | modem-m1-run.sh: PROBE/START capture, 720 s, adb pinned to the 4.9 phone (R11) |
| rom-ram/src | `5ed6149` | modem-m1-dumps.sh: identity before root and in every command, usable samples, budgets (R11) |
| rom-ram/src | `f694334` | RUN-SHEET: modem M1 checklist and procedure (round 11, no repack) |
| kernel | `b2a6f1b0e` | Documentation: crownlte: modem-1.md round 11 |
| rom-ram/src | `bebd124` | modem-m1-run.sh: the M0-tested capture only, rc 4/5 reported (R12) |
| rom-ram/src | `e0e85a3` | modem-m1-dumps.sh: S48 rate rules, INT/TERM cleanup, bounded helper (R12) |
| rom-ram/src | `293bf43` | RUN-SHEET: modem M1 run by the agent, owner hang section, checklist fixes (round 12) |
| kernel | `debbb0351` | Documentation: crownlte: modem-1.md round 12 |
| rom-ram/src | `9348966` | RUN-SHEET: modem M1 C20 logcat tail, owner decision (a) |
| kernel | `75eff2594` | Documentation: crownlte: modem-1.md C20 logcat tail decision |
| rom-ram/src | `a79bbea` | run-trial.sh, restore-after-hang.sh: deferred signals, reboot watch, launch evidence, bounded calls; mocked test (R13) |
| rom-ram/src | `6efb1a1` | modem-m1-run.sh: in-flight writes not read, rc 6, START frame (R13) |
| rom-ram/src | `b9eb3d4` | modem-m1-dumps.sh: integer rate threshold, logged cleanup, -t transport (R13) |
| rom-ram/src | `359d8e8` | RUN-SHEET: modem M1 round 13 (handoff fence, owner go-ahead, S54/S58/S59) |
| kernel | `660679267` | Documentation: crownlte: modem-1.md round 13 |
| rom-ram/src | `c98bbc8` | rt-op.sh, rt-journal.sh, run-trial.sh, restore-after-hang.sh: phone-side journaled RECOVERY writes (R14) |
| rom-ram/src | `9be580c` | modem-m1-run.sh: RECOVERY through the phone journal, bounded calls (R14) |
| rom-ram/src | `3ed9506` | modem-m1-dumps.sh: an in-flight connect settles before the disconnect (R14 S71) |
| rom-ram/src | `2fef119` | RUN-SHEET: modem M1 round 14 (journaled writes, go-ahead after window 1, S66/S68/S70) |
| kernel | `1d6c86f66` | Documentation: crownlte: modem-1.md round 14 |
| rom-ram/src | `682ce4d` | rt-op.sh, rt-journal.sh, run-trial.sh, restore-after-hang.sh: journaled dispatches under a phone-side lock, no same-boot reboot override (R15) |
| rom-ram/src | `41ac694` | modem-m1-run-test.sh: an open dispatch is restored over, not verified (R15) |
| rom-ram/src | `26e6951` | RUN-SHEET: modem M1 round 15 (dispatch/lock/cancel, --reboot-first, --status) |
| kernel | `915de5b76` | Documentation: crownlte: modem-1.md round 15 |
| rom-ram/src | `4989776` | run-trial.sh: a capture supervisor and the expected image digest (R16) |
| rom-ram/src | `6893443` | RUN-SHEET: modem round 16 (capture supervisor, expected image digest) |
| kernel | `edc9acfd5` | Documentation: crownlte: modem-1.md round 16 |
| rom-ram/src | `0380746` | rt-op.sh, rt-journal.sh, run-trial.sh, restore-after-hang.sh: one device-side authority, strict journal (R17) |
| rom-ram/src | `8e0b0d4` | modem-m1-run.sh: exit status from the final verification, bounded child wait, digests passed (R17) |
| rom-ram/src | `7497da7` | modem-m1-dumps.sh: hard escalation and bounded process-tree cleanup (R17 S80) |
| rom-ram/src | `75620a9` | RUN-SHEET and REHEARSAL-r17.md: round 17 (hold until the rehearsal) |
| kernel | `a8cecfd3c` | Documentation: crownlte: modem-1.md round 17 |
| rom-ram/src | `1fc91f9` | rt-op.sh, rt-journal.sh, run-trial.sh, restore-after-hang.sh: fenced verification, signals, reboot-cmd, Windows tree (R17b) |
| rom-ram/src | `18a8a1a` | modem-m1-run.sh: fenced RECOVERY verification (R17b) |
| rom-ram/src | `2962ec3` | RUN-SHEET and REHEARSAL-r17.md: round 17b |
| kernel | `c8701bd36` | Documentation: crownlte: modem-1.md round 17b |
| rom-ram/src | `f815f90` | rt-op.sh, rt-journal.sh, run-trial.sh, restore-after-hang.sh, capture-launcher.ps1: kernel lock, exact journal, one owner, one final verdict, job-object capture (R18) |
| rom-ram/src | `5f28c1d` | modem-m1-run.sh: one owner, a fresh final verdict printed last, the second TERM forwarded; modem-m1-make-record.sh (R18) |
| rom-ram/src | `61b1205` | RUN-SHEET and REHEARSAL-r17.md: round 18 |
| kernel | `48d694ddf` | Documentation: crownlte: modem-1.md round 18 |
| rom-ram/src | `2d00267` | rt-op.sh, rt-journal.sh, run-trial.sh, restore-after-hang.sh, capture-launcher.ps1: durable appends, lock identity, pipe-held owner lock, one verdict, recovery-update preflight (R18b) |
| rom-ram/src | `8be0554` | modem-m1-run.sh: signals forwarded as TERM, rc 3 only unverified, recovery-update preflight (R18b) |
| rom-ram/src | `c21cdcf` | RUN-SHEET, CHANGES-r18b.md and the review-copy maker: round 18b |
| kernel | `024251d71` | Documentation: crownlte: modem-1.md round 18b |
| rom-ram/src | `6a896c9` | rt-op.sh, rt-journal.sh, run-trial.sh, restore-after-hang.sh: exclusive init, restart command checked, O_DIRECT read-back, owner token, one verdict, transport reaped (R18c) |
| rom-ram/src | `6df482a` | modem-m1-run.sh: held signals counted, one verdict (R18c) |
| rom-ram/src | `2f01a78` | RUN-SHEET, CHANGES-r18c.md, make-review-copy.sh --neutral: round 18c |
| kernel | (this file) | Documentation: crownlte: modem-1.md round 18c |

## 2. What was ported

The 4.9 sources were stripped with `unifdef` using 4.9's own `.config`
(`/mnt/ssd/modem1-tools/strip49.sh`), then ported. 14,494 lines in total.

| 6.12 file | 4.9 file | Notes |
|---|---|---|
| `drivers/misc/modem_v1/modem_main.c` | `modem_main.c` | platform driver `mif_sipc5`, DT parse, probe, shutdown, suspend/resume |
| `modem_io_device.c` | `modem_io_device.c` | misc/net io devices, ioctls (behind the gate), SIPC5 framing |
| `modem_ctrl_ss310ap.c` | `modem_ctrl_ss310ap.c` | CP power/reset/boot handshake; keeps its name for the `ds_detect` path |
| `link_device_shmem.c` | `link_device_shmem.c` | shared-memory link, SBD rings, mailbox commands, secure boot, CP DVFS |
| `link_device_memory_{sbd,snapshot,flow_control,debug}.c`, `link_device_memory.h` | same | SBD rings, snapshots, flow control |
| `modem_utils.[ch]`, `modem_variation.[ch]`, `modem_notifier.c`, `modem_prj.h`, `modem_v1.h`, `include/{sbd,sipc5,circ_queue,link_device_memory_config}.h` | same | |
| `modem_gate.[ch]`, `include/modem_ioctl.h` | new | owner gate G-CP and the boot state machine; the user ABI header |
| `drivers/misc/mcu_ipc/{mcu_ipc,shm_ipc}.c`, `include/linux/{mcu_ipc,shm_ipc,modem_notifier}.h` | `drivers/misc/mcu_ipc/*` | mailbox and shared-memory windows |
| `drivers/soc/samsung/cal-if/pmucal_cp.c`, `cal-if.c` | identical in int16 | `cal_cp_ctrl_read()`; the table drift fix |

Dropped, as the design says (DESIGN 4.1): KLAT, CP RAM logging, ARGOS, packet log, IOSM, smapper
(never active on 4.9: `CONFIG_CP_SMAPPER` unset), LLI/HSIC/C2C/PCIe/SPI link types, GPIOs (none on
crownlte), exynos-snapshot hooks, the 0xDEB "CP debug" reset escape, every payload printer, the
`net/core` zero-copy free hook, kernel file I/O, and the CP crash-dump readers (refused, D5).

## 3. Owner gate G-CP and the boot state machine (`modem_gate.c`)

The DT flags sit on the `mif_pdata` node:

| DT | Gate | Used by |
|---|---|---|
| no node | the driver does not probe | every daily DTB |
| `samsung,crownlte-cp-readonly` | closed + read-only discovery snapshot | M0 trial DTB |
| `samsung,crownlte-g-cp` | **armed** | M1 trial DTB |
| both flags | closed (a DT error never arms) | none |

**Closed:**
- Nodes, sysfs, `STATUS` and the read-only ioctls work.
- Every request that could power the CP, write the mailbox, write CP memory or write the PMU returns
  `-EPERM` with one line, `<node>: ioctl 0x<cmd> by pid <tgid> refused: G-CP closed` (R2: the numeric TGID, never the task name).
- The mailbox stays disarmed: `mcu_ipc` refuses and counts every register write, and no mailbox,
  CP_FAIL or CP_WDT interrupt is requested.
- `misc_open`/`vnet_open` send no `INIT_END`, `write()` on the link returns `-EPERM`, and
  suspend/resume/shutdown never touch the CP.
- **CP memory in M0** (corrected in R1: round 0 implied M0 never maps it). M0 maps CP memory as
  the design allows, and writes none of it:
  - `shm_ipc` probe maps the first page of `modem_if` (WC), copies the MEM table (TOC + 0xa0) once,
    as 4.9 does at every boot, and unmaps the page. R5: the table is checked against both no-map
    reservations (section 4, "CP memory map"); the `cp_ram_logging` reservation is never mapped.
  - Link creation maps the IPC window (`ipc_off` 0x08000000, 5 MiB) and the ZMB window (0x08500000,
    11 MiB) WC, and only computes pointers into them.
  - While closed nothing reads or writes either window: `INIT_END`, `write()`, the SBD ring setup
    (the CP's `INIT_START`) and the RX paths (no mailbox interrupt) never run, and the `rb_info`
    sysfs node prints "empty" for rings that were never set up.
  - The BOOT and VSS windows are never mapped in M0.

**Armed:** the 4.9 protocol, with these rules:

| Request | Rule (both checked in `modem_gate.c`, host-tested) |
|---|---|
| `SECURITY_REQ` mode 0, 2 | allowed; the first one runs `cal_cp_status()`/`cal_cp_init()` (as 4.9); **mode 0 first unmaps the BOOT window** and marks it secured whatever EL3 answers; a mode 2 that returns `CP_NO_ERROR` (0) releases it |
| first `SECURITY_REQ`, CP status read or init fails (R1 S4: a PMUCAL wait timeout, or EL3 refusing a `CP_CTRL` read/write, which PMUCAL now returns) | the error goes back to cbd; **the secure-boot SMC is skipped** (SSS clock released); the gate records `cp_failed` (and `cp_partial` once the init sequence started) and refuses every later request that could power, reset or boot the CP with `-EPERM` ("CP init failed in this boot (reboot to retry)"); `MODEM_OFF` and shutdown still stop a partly powered CP. 4.9 ignored the failure, marked the CP powered and issued the SMC |
| `SECURITY_REQ` mode 1 (dump), 5 (RAM logging) | refused (D5, D10) |
| `XMIT_BOOT` mode 0 | allowed only while the BOOT window is not secured (maps it on demand) |
| `XMIT_BOOT` mode 1 (dump boot loader) | refused (D5) |
| `MODEM_ON`, `BOOT_ON`, `BOOT_OFF`, `DL_START` | need a CP powered in this boot (`cal_cp_init()` ran); 4.9 always issued them after `SECURITY_REQ`, and `AP2CP_CFG` (0x14820000) is unpowered before that |
| `MODEM_OFF`, shutdown, reboot | stop only a CP this boot powered or partly powered (`mg_cp_stop_needed`; 4.9 asserted the CP reset unconditionally); `INIT_END`, IPC writes and the suspend/resume PM notices need a CP that completed init (`mg_cp_running`) |
| a stop (R2 S8, S9) | the stop asserts the CP reset; the PMUCAL `cp_reset_assert` sequence ends with a wait for `CENTRAL_SEQ_CP_STATUS` = 0x80, so success is a **confirmed** stop. **Confirmed:** the gate clears the powered and running state (`mg_cp_stopped`); `INIT_END` and IPC writes are refused, and the next `SECURITY_REQ` goes through the first-init status check again; the failed-init latch and the secured BOOT window stay. **Failed:** `MODEM_OFF` returns the error, shutdown logs `--- CP stop FAILED`, and the CP stays "possibly powered" (`mg_cp_stop_failed`: not running, stop still needed, every power/reset/boot request refused until reboot). `MODEM_RESET`'s assert/release failures are handled the same way |
| `DUMP_START`, `RAMDUMP_START`, `SHMEM/VSS/ACPM/CPLOG_FULL_DUMP` | refused in every state (debug level LOW never asks, D5) |
| `CP_UPLOAD` | log only (operation and length; R1 S1), returns 0, no panic, in every state (D5) |
| ioctls without a 4.9 handler (cbd 0x36, 0x65, 0xde; RIL 0x61) | `-EINVAL`, as 4.9 |

The boot-state ioctls are serialised by `mc->boot_lock`. After CP boot the AP touches only the
IPC, ZMB (data) and VSS (voice) windows; the dump paths that read the BOOT/MAIN/NV range are refused.

## 4. 6.12 differences and 4.9 bugs fixed

| Area | 6.12 | Why |
|---|---|---|
| PMU CP control | `CP_CTRL_NS/S` only through `SMC 0x82000700` (`cal_cp_*`, `cal_cp_ctrl_read()`); all CAL CP calls serialised under a spinlock (the CP_FAIL/CP_WDT handlers run in hard IRQ) | a non-secure MMIO read of PMU+0x30 aborted on 6.12 (`suspend-s0.md:464,537`) |
| PMUCAL table drift | the read-modify-write value is computed per call | 4.9 ORed live bits into the static table (`CP_CTRL_NS` 0x002016a2 at LOG49:949, 0xc02016a2 at LOG49:1298) |
| shared memory | `memremap` WC for BOOT, IPC, VSS and ZMB; ZMB frames are always copied out of their cell; offsets/lengths from the CP bounds-checked; `dma_wmb`/`dma_rmb` around ring pointers | `modem_if` is `no-map` on 6.12, so no linear map or DMA API; resolves DESIGN R6 for correctness (M4 measures throughput) |
| BOOT window | mapped only by `XMIT_BOOT`, unmapped before the mode-0 SMC | TZASC: EL3 owns the range after secure boot (DESIGN section 2) |
| CP memory map (R5, M0 HW) | `shm_ipc_map.h`: count and contiguity as 4.9 (K49 `shm_ipc.c:395-415`); IPC/VSS/VPA/ZMC wholly inside the no-map `modem_if`; LOG wholly inside the no-map `cp_ram_logging` reservation (DT compatible `exynos,cp_ram_logging`, as 4.9), never mapped; other tags inside one of the two, else refused; a failure logs the bin, its kind and the check, never the tag; `modem_if` must be no-map; the windows cp/VSS/IPC/ZMB and the derived VSS parameter window inside `modem_if` | 4.9 checked only count and contiguity and kept both reservations in the linear map (and freed `cp_ram_logging` to the page allocator with CP RAM logging off); round 0-2 refused the LOG bin outright (M0 HW 2026-11-19) |
| logging (R1 S1) | **no CP or userspace bytes in kmsg** (printable IMEI/NV bytes would survive any sanitiser into the serial and pstore captures):<br>- `CP_UPLOAD`: the operation and the length; the user text is copied as 4.9 did (same `-EFAULT` cases), measured and wiped.<br>- R2 S1: no task name (`current->comm` is set by userspace with `PR_SET_NAME`, and an IMEI fits): the open/release, `CP_UPLOAD` and refusal lines carry the TGID.<br>- `GET_CP_BOOTLOG`: the length only; the CP text is never read.<br>- A bad frame: offsets only, no header bytes.<br>- The clock table: logged from the kernel's own tables, never read back from CP-writable memory (4.9 printed its strings and looped on its counts).<br>- The MEM table version: logged as a number.<br>`modem-abi-check` P1 parses all 486 log calls (section 7) | privacy (DESIGN 1.5, R7; Sol R1 S1) |
| mailbox arming (R1 S2) | `mcu_ipc_arm()` installs the interrupt first, disabled, while writes are still refused; a failed request changes nothing (writes stay refused, a later call retries); then writes are allowed, `INTCR1` cleared, the interrupt enabled; `armed` implies `irq_installed`; calls serialised | round 0 set `armed` first and kept it after a failed request |
| probe failure (R1 S3) | CP_FAIL/CP_WDT are device-managed (freed and synchronised before devres frees `mc`); devres actions release the mailbox callbacks of `mc` and of the link (and cancel the link's QoS work) on any later probe failure, and the link creation error path releases them before `kfree(mld)`; `mcu_ipc_unregister_handler()` synchronises with a running handler, which reads the callback and its data as a pair under the lock | round 0 leaked a non-devm IRQ with a pointer to freed `mc` |
| board revision | `androidboot.revision=` as 4.9, else DT `model_info-system_rev` ("028" → 28) | 6.12 trials have no `androidboot.revision` |
| mailbox | disarmed until G-CP; `GATE_MAILBOX_AP2CP` held (HWACG, so enable/disable are no-ops: it cannot be gated); the interrupt is wake-enabled | s2idle needs it to wake on CP traffic; deep sleep wakes through the PMU mask, as 4.9 |
| CP DVFS | CL0/CL1 `freq_qos` on policies 0/4 (ECT tables, as 4.9); MIF/INT `dev_pm_qos` on the int16 acpm-devfreq devices; **the MIF/INT tables written to the CP are 6.12's devfreq levels** (8 MIF levels, not ECT's 11; ECT stays the fallback) | 6.12 runs 8 MIF levels; a CP index must name a level the AP can deliver |
| sleep | CP wakelock = wakeup source; PDA_ACTIVE and kernel time sent to the CP at suspend/resume only for a CP powered in this boot; the existing `exynos9810-sleep` rule stays (deep refused while `CP_STAT` = 0, unless `samsung,sleep-with-cp-off`) | fits the arbiter: no new veto, no wake bit change |
| crash | a CP crash releases the CP wakelock and every CP DVFS floor | 4.9 kept both until the CP rebooted |
| GRO | only inside the link's own NAPI poll (per-CPU `mif_gro_napi`) | 4.9 used a Samsung `napi_get_current()` |
| reboot / power-off | `modem_shutdown()` in device shutdown, before the int16 G-POWEROFF sys-off handlers | no CP traffic cut mid-way |
| 4.9 bugs | `NUM_SIPC_MULTI_FRAME_IDS` was `(2 ^ 7)` = 5 (overran `sk_multi_q[]`); `free_mif_buff()` tested the cell unlocked and accepted the pool end; `kfree()` of devm memory; `BUG()` on a probe error; unchecked ECT level counts; the CP boot log printed without a terminator; a failed ZMB cell offset was written to the ring as an offset; CP init and PMUCAL `CP_CTRL` SMC errors ignored (R1); the mailbox handler read the callback unlocked (R1) | all fixed |

## 5. User ABI checklist (each compared with 4.9 by `modem-abi-check.py`)

| Item | 6.12 | 4.9 reference |
|---|---|---|
| platform device | `10000.mif_pdata` (node `mif_pdata`, `reg = <0 0x10000 0>`), driver `mif_sipc5`, compatible `sec_modem,modem_pdata` | DT49:12234-12235; `modem_main.c:639,992` |
| misc nodes | `umts_boot0` (215), `umts_ramdump0` (225), `umts_ipc0` (235), `umts_ipc1` (236), `umts_rfs0` (245), `umts_csd` (1), `umts_router` (25), `umts_dm0` (28), `umts_cass` (35), `multipdp`, `multipdp_hiprio`; dynamic minors, standard misc uevents | DT49:12317-12561; `modem_io_device.c:1506,1569` |
| net devices | `rmnet0..7` (ch 10-17), `ARPHRD_RAWIP`, `IFF_POINTOPOINT\|IFF_NOARP\|IFF_MULTICAST`, MTU 1500, 2 TX queues | DT49:12415-12510; `modem_io_device.c:1383-1396,1550` |
| not created (region-gated, `CONFIG_OPTION_REGION` = "" as 4.9) | `smd4` (kor_skt), `umts_ciq0` (usa_att) | DT49:12571,12585; `modem_main.c:820-824` |
| ioctls | all 38 `_IO('o', nr)` numbers identical (0x19 ON ... 0x59 CPLOG_FULL_DUMP, 0xCE/0xCF) | `modem_prj.h:74-128` |
| `enum modem_state` | identical order (OFFLINE ... CRASH_WATCHDOG) | `modem_prj.h:152` |
| `struct modem_firmware` | 28 bytes packed (DESIGN says 32: wrong), offsets equal | `modem_prj.h:176` |
| `struct modem_sec_req` | 16 bytes packed | `modem_prj.h:185` |
| `struct crash_reason` | 516 bytes | `link_device_memory.h:263` |
| `struct std_dload_info` | 12 bytes packed | `include/sipc5.h:255` |
| `struct shmem_srinfo` | 4-byte header | `link_device_shmem.c:2619` |
| sysfs `10000.mif_pdata/{do_cp_crash,modem_state}` | identical | `modem_main.c:739-740` |
| sysfs `10000.mif_pdata/shmem/*`, `napi/*` | identical names (`force_use_memcpy` reads 1, refuses 0) | `link_device_shmem.c:3343,3469` |
| sysfs `misc/multipdp/{waketime,loopback,txlink}` | identical | `modem_io_device.c:107,136,168` |
| `/sys/module/modem_ctrl_ss310ap/parameters/ds_detect` | identical (0664, own built-in object; checked in the built `.o`) | `modem_ctrl_ss310ap.c:200` |
| `/sys/module/modem_utils/parameters/{dflags,wakeup_dflags}`, `link_device_shmem.gro_flush_time` | paths kept; `dflags` select nothing (no packet log) | `modem_utils.c:76,80`; `link_device_shmem.c:2314` |
| tolerated-absent paths (absent on 4.9 too) | `10000.mif_pdata/sim/ds_detect`, `umts_dm0/dm_state`, `/sys/kernel/clat/*`, `/dev/drb` | DESIGN 4.3 |

## 6. 4.9 parity table

| 4.9 behaviour | 6.12 here | Stage |
|---|---|---|
| CP secure boot, ONLINE about 2.3 s after cbd starts (LOG49:704-1503) | same protocol; gate armed in M1 only | M1 |
| `mbox dump` lines around CP_START/INIT_END | kept (register values, not payload) | M1 |
| `LNK-RX/LNK-TX` 16-byte payload lines (975 in LOG49) | removed | - |
| rild opens ipc1/ipc0/rfs0 → INIT_END (LOG49:1567-1580) | same; clock table: CL0 14, CL1 21 as 4.9, **MIF 8** (4.9: 11), INT = 6.12 INT levels | M1 (rild runs) |
| CP DVFS requests → PM QoS floors | freq_qos / dev_pm_qos | M4 |
| CP wakelock, PDA_ACTIVE, CP_STAT sleep gate | wakeup source; PDA_ACTIVE for a powered CP; the int16 arbiter's CP_STAT rule | M5 |
| silent reset (debug LOW), dumps only at MID/HIGH | dumps refused; re-init path via the state machine | M6 |
| `CP_UPLOAD` panic | log only, length only (D5, R1 S1) | all |
| NV writes through RFS | EFS read-only in M0-M1 (EROFS) | M7 |
| KLAT, CP RAM logging | not ported (D10) | - |
| call audio via ABOX VSS | not in this task (D9) | M3b |

## 7. Tests (`tools/testing/crownlte/modem-tests.sh`)

| Test | Result |
|---|---|
| `modem-gate-test.c` (the real `modem_gate.c`): table of every 4.9 boot0 ioctl × 8 gate states (R1: init failed with a partly powered CP, status read failed), the LOG49 boot sequence (first boot, silent reset, failed re-init, failed mode 0), M0 refusals, the failed-init sequence, 5000 random sequences (now drawing status/init failures, R2: and stop/reset outcomes) against an independent model; R2: 10 gate states (confirmed stop, failed stop) and the stop sequences | **PASS 1,526,589 checks**; `modem-gate-mutants.sh` **39/39 caught** (R1: 13 failure-rule mutants; R2: 8 stop mutants) (R7, S17: a mutant counts only on the test's own failure; gate 39/39, framing 15/15) |
| `modem-framing-test.{c,sh}` (the real `sipc5.h`, `circ_queue.h`, `sipc5_build_config/header` extracted from `modem_io_device.c`): header round trip, padding, multi-frame id/more bit, ring write/read at every wrap, space/usage, start-byte and length checks | **PASS 204,242,098 checks**; **15/15 mutants caught** |
| `modem-shm-map-test.c` (R5, M0 HW): `drivers/misc/mcu_ipc/shm_ipc_map.h` compiled unchanged; the table this phone left after 4.9 (PASS), each placement rule (each known bin past `modem_if`, inside `cp_ram_logging`, exact fits, empty bins; LOG inside `modem_if`, straddling, without or with a mapped `cp_ram_logging`; unknown tags in either reservation, straddling, outside), the 4.9 count and contiguity rule against 4.9's own code (32-bit wrap included), the tag match against 4.9's `ntohl` + `strncmp` for every top byte and a byte sweep, 300,000 random tables against an independent 128-bit model | R5: PASS 6,128,270, 22/22. **R6 (S1/S3): also the production MEM decoder against 4.9 over a sweep, the extraction and the window check (warm MEM0 as observed, cold DT fallback, derived VPA past modem_if, IPC below 4 MiB, each rule at its boundary, 200,000 random window sets against a model): PASS 28,908,855 checks**; `modem-shm-map-mutants.sh` **36/36 caught** (S8: a mutant counts only if it builds and the test fails). **R7 (S18): ZMB right after IPC (a page after, one byte overlapping, before IPC, an IPC end only a 64-bit sum sees, the cold DT layout): PASS 28,908,865 checks, 39/39 mutants** |
| `modem-sbd-layout-test.{c,sh}` (R6, S1): `sbd_layout_check`, `desc_alloc` and `buff_alloc` extracted unchanged from `link_device_memory_sbd.c`, with the real `sbd.h` regions and descriptor structs: the phone's rings fit 5 MiB and not 4 MiB, the check equals a simulation of the INIT_START allocations (descriptor region cleared, global descriptor, RBP arrays, per ring buffers and vectors), exact fits, 32-bit product wraps, too many channels, allocators at their ends, 100,000 random layouts | **PASS 855,348 checks**; **13/13 mutants caught**. **R7 (S16): the u16 ring length and buffer size, 8-byte slots in DL zero-copy rings (UL and non-zero-copy rings exempt, empty rings allowed), modelled in the simulation and the random layouts: PASS 855,772 checks, 20/20 mutants** (the 32-bit product mutant dropped: equivalent under u16). **R8 (S24): DL zero-copy rings of 0 and 1 slots refused, 2 accepted, one-slot UL and non-zero-copy rings unaffected: PASS 855,448 checks, 22/22 mutants** |
| `modem-abi-check.py`: ioctl numbers, `modem_state`, struct layouts compiled from both trees, the trial DTB `mif_pdata` node against the 4.9 DTB (297 properties), node names, sysfs names, `ds_detect` in the built object; **S1: no file/block-device/VFS call, no `panic()`, no payload printer in the driver (it cannot write EFS or RADIO)**; **P1 (R1): every printk-family call of `modem_v1` and `mcu_ipc` (486) parsed: scalar conversions or `%s` on a listed kernel-owned string only, no argument indexing or dereferencing a byte buffer, reading CP memory bytewise or copying from userspace, conversion count = argument count, the forced-crash reason a literal at every call; R2: no userspace-chosen name (task name, file/dentry name, renameable net device name), and `current->comm` is no longer allowed** | **PASS 4,503 checks** (R5: 4,639, 497 log calls; R6: 4,685, 503; R7: 4,712, 506; R8: 4,720, 507); `modem-abi-mutants.sh` **33/33 caught** (27 source incl. 16 P1, 6 DTB) |
| vehicle `modem-vehicle-check.py` (rom-ram): read-only opens, read-only loops, read-only mounts, RADIO only in M1 at 0440, TEE_T2 exclusion, fatal on failure; no EFS bytes in the M0/M1 ramdisks; R1: V7 the NV guard (M1 fatal before RADIO, M0 log only, read-only, rild's constants), V8 `modem-check.sh` (both EFS aliases one read-only loop, EROFS for file and directory creation, the per-stage values, NV fallback lines counted, nothing printed), V9 the stage and NV-watch wiring in `gen_payload.py` and the built rc; R2: V8 the blind-capture logic (S7), V10 the NV reference barrier (M1 only, read-only, whole-file size and sha256, no hash logged, fatal before RADIO), V11 `modem-m1-run.sh` (M1_GO gate, pack checksum, zero tail, 4.9 only, two equal samples, only size and hash read on the phone and never printed, `run-trial.sh` unchanged, patched copy deleted); R3: V12 the wrapper's RECOVERY handling (`run-trial.sh` and its restore image checked, RECOVERY normal before, armed from `run-trial.sh` on, the only phone write is the `dd` of the checked bright image to RECOVERY on 4.9, independent verification, EXIT/INT/TERM traps, status propagated) | **PASS 122 checks** (100 source + build-66/67; R5: build-55/56; R6: 126 with V13 (the import only after a passing check, the live rule only in the copy check and only for K files) and build-57/58, 78/78 mutants; R7: 131 with V13 the exact live pairs and V14 the once-per-boot checks and probe, and build-68/69, 82/82 mutants; R8: 133 with V13 the canonical-slot rule and V15 the NV watch until the teardown with numbered polls, and build-70/71, 85/85 mutants; R9: 137 with the packed-K-line check (S30), negative-tested on a scratch copy); `modem-vehicle-mutants.sh` **74/74 caught** |
| vehicle `modem-m1-run-test.sh` (rom-ram, R3 S10): the wrapper against a fake adb (phone state in files) and fake `run-trial.sh` scripts. Cases:<br>- success;<br>- `run-trial.sh` restore failed (the wrapper restores it, or cannot);<br>- the phone never returns;<br>- the phone back on the trial kernel;<br>- `run-trial.sh` exits 0 with RECOVERY armed (restorable or not);<br>- wrong bright image;<br>- SIGTERM and SIGINT during the trial (reaction within 10 s; phone on 4.9 or on the trial kernel);<br>- SIGTERM before arming;<br>- the refusals: no `M1_GO`, unstable NV, RECOVERY not normal before, `run-trial.sh` without the verified restore or with another restore image, tampered pack, non-zero tail.<br>It checks the record in the flashed image, the patched copy deleted, the staged phone copy removed, and no NV hash printed. Runs on gekko and on the PC (Git Bash) ; R4 S11: the final RECOVERY line asserted on every refusal (no M1_GO, pack, tail, capture script, run-trial.sh checks, phone unreachable or not on 4.9, RECOVERY not normal before: refused with no write), on interruptions before arming (before and after the RECOVERY check), and after a trial ; R11 S37: a READY-only capture script and capture-seconds 600, 699, 901 and `abc` refused before any write, 700 accepted, `run-trial.sh` given 720 s and the capture script, every adb call pinned to `<SERIAL>` although the caller set another `ANDROID_SERIAL` ; R12 S49: a third argument and a capture with another hash refused, run-trial.sh rc 4 reported as `M1 DID NOT RUN` and rc 5 as `M1 FAILED`, each with RECOVERY verified and never `RESULT: rc=0` ; R13 S53/S55: run-trial.sh stopping with a write in flight (`flash-start` last) or uncertain (`flash-uncertain`): RECOVERY not read, possibly armed; rc 6 reported as INDETERMINATE; rc 0 without `PROBE + ROMRAM-START sent` turned into rc 5 ; R14: the fake phone journal and the journaled restore; a flash still running when run-trial.sh died is awaited and the restore follows its end; a write that never ends and a pending reboot fence the restore (MAY STILL BE ARMED, nothing written); a hanging adb call is bounded; a missing journal library refuses; R15: an open dispatch with RECOVERY normal is restored over (the fake restore cancels it), not verified; R17: the fake phone runs the real round-17 `rt-op.sh`; S78 (rc 4 with RECOVERY left armed is 3), S79 (the image and capture digests passed), S80 (a child that ignores TERM: bounded, never verified beside it); TERM with the phone on the trial kernel is now 3 | **PASS 133 checks** (gekko, PC); `modem-m1-run-mutants.sh` **39/39 caught**. **R17b (Sol R11 #1): a competing flash in flight at the final read and at the preflight read: PASS 135 checks (gekko, PC), 41/41 mutants caught** (incl. the R3 behaviour that printed "not armed" without a verification). **R18b: one verdict line per run, the double INT, the recovery-update preflight, rc 1 when the final verdict verified RECOVERY; the signal checks load-independent: PASS 153 checks (gekko, PC), 45/45 mutants caught**. **R18c: one verdict when a TERM comes during the owner step or after the printed verdict, held signals counted: PASS 156 checks (gekko; neutral copies 156), 48/48 mutants caught** |
| PC `run-trial.sh`, `restore-after-hang.sh`, `rt-journal.sh`, `rt-op.sh` (rom-ram, R13-R17): `run-trial-test.sh` with a fake adb that runs the REAL `rt-op.sh` detached, with the phone paths mapped to state files (images hold their own hash; a fake sha256sum/dd, optionally slow), a fake capture and an identity cygpath. Cases:<br>- the normal run (journal lines and order, the reboot with the trial image, every call pinned), a preset ANDROID_SERIAL, a READY-only capture, archiving;<br>- refusals before arming (not 4.9, RECOVERY, source, boot id, unwritable or unreadable journal, an unfinished write from another boot, a reboot pending on this boot) and an earlier pending reboot confirmed;<br>- **Sol R9:** HUP/TERM/INT mid-flash (no restore over the live flash), the adb client failing while the remote write finishes later, a write that never ends (uncertain), **a late reboot acceptance** (INDETERMINATE, no restore, the later reboot with the trial image, then restore-after-hang restores), **transient offline/unauthorized and a single none**, a definite refusal (rc 4), a non-definite reboot error (accepted), **SIGKILL of run-trial.sh mid-flash** (the phone write finishes, the restorer waits for it), **SIGKILL of the phone-side writer** (its dd goes on: no write until it ends, then closed abandoned), rt-op.sh busy and bad-source refusals;<br>- an empty boot id after the return (rc 6, no restore, also with a failed capture), the same boot after the return (rc 3, no restore);<br>- launch evidence: done bytes=0, probeSent=False, no done line, a failed capture, a good line with exit 1, **no container record** (rc 5);<br>- no return (rc 2), a failing restore (rc 3), TERM during the capture and mid-reboot, the sleep-trial call;<br>- restore-after-hang: already normal, restore, bad source, no adb, not 4.9, a pending reboot and an unfinished write (refused; --accept-unfinished with a wrong and the right id), a run-trial.sh running;<br>- **R15 (Sol R10):** the phone-side journal, lock and liveness commands run for real on the mapped files; **B1** a dispatched flash whose launch arrives after the restorer started (the restorer cancels it; the late launch refuses; RECOVERY stays normal), the same inside run-trial.sh (a flash that has not started is cancelled by the exit restore, rc 1), an open dispatch fencing a new trial, a dispatch of another boot not fencing, a dispatch that could not be journaled never launched; rt-op.sh under its lock (superseded, cancelled, conflicting, duplicate, stale-boot and undispatched ops refuse; live, ownerless and group-alive locks are busy; a dead holder's and another boot's lock are broken; racing restores never both write); **B2** the same-boot override refused and no restore under the late reboot, --reboot-first (wrong id, the normal reboot confirmed by a new boot id, a reboot that does not happen, nothing pending); journal failures (unreadable, missing, sync failing, appends lost, unwritable after the flash: never rc 0/4; an open entry beyond the last 80 lines; rt-op.sh with a failing sync or read-back writes nothing); an unknown liveness; --status;<br>- **R16:** the capture supervisor (stubs whose write or close never returns, with a child, ignoring termination; a TERM meanwhile: rc 5, the timeout within the deadline, the stop within the grace, one tree termination, the RECOVERY steps as usual) and the expected image/capture-script digests (matching, different, conflicting, invalid, a staged copy differing, changed before the flash);<br>- **R17 (Sol R10c):** rewritten for the device authority: the fake adb runs the real `rt-op.sh` for every subcommand and launch (late, twice), and its reboot op through a fake `reboot` on a restricted PATH; the S72-S79 reproductions (a duplicate launch, a reboot op of an earlier boot during a restore, journal damage of ten kinds, an adb hash answer with rc 124, corruption after the read-back, a slow reboot step and a capture that ends after its deadline, octal seconds, a survivor and a surviving child by Windows pid, no Windows pid, TERM during the restore, a staged image replaced after the hash, a capture script changed during the flash); the lock (live, dead, garbage, group alive, another boot, a stale break lock, racing restores, ln -s exclusivity); admission (superseded, cancelled, conflict, undispatched, duplicate, stale boot, reboot-pending rules); --init-journal and --status | **PASS 194 checks** (gekko, PC Git Bash); `run-trial-mutants.sh` **81/81 killed**. **R17b (Sol R11, R11c, rehearsal A2, durability): the fenced verification (rt-op.sh verify; a competing flash in flight or dispatched at the restorer's, the preflight's and the read-back's own read; a lying device read), TERM after the reboot request (once, to every process, before the request, twice), a reboot command that queues and fails or is killed, native Windows children of the capture (left running, ended first, surviving the deadline stop, a failed query, no Windows pid), phone/a2.sh and refused workers (restore, flash, reboot), a power-cut sweep of the journal (21 cases): PASS 255 checks (gekko, PC Git Bash); `run-trial-mutants.sh` 107/107 killed** (each stops at its first failing check) (with a baseline run first; run in parallel). **R18b (Sol R13-D/R13-P): D1-D8 and P1-P9 schedules (each failing on round 18): PASS 370 checks (gekko; the sanitized review copies run as a set: PASS 370; PC Git Bash: 367 of 370, the 3 load- and Windows-pid test artifacts fixed and re-run alone; real Windows: capture-launcher-test 4, capture-supervisor-wintest 8), `run-trial-mutants.sh` 175 mutants: 172 killed by an assertion, 3 survived and were fixed in the tests, then killed on the final test with the 17 whose killing case changed (20/20); 0 by the watchdog, 0 harness errors, 0 broken**. **R18c (Sol R14-D/R14-P): B1, B2, S1, S2, PB1, PB2, PS1-PS3, PS5 schedules (each failing on round 18b): PASS 398 checks (gekko; plain and neutral review copies 398 each; PC: the affected cases), 199 mutants: 197 killed by an assertion, 2 survivors fixed in the tests, then 2/2 killed; 0 by the watchdog, 0 harness errors, 0 broken** |
| vehicle `modem-m1-dumps-test.sh` (rom-ram, R10 S34, R11 S42/S43): `modem-m1-dumps.sh` against a fake NCM helper and a fake adb that executes the real remote commands with the device paths mapped to state files (the phone-side identity guard runs for real; reads are logged only when the payload runs), with `ANDROID_SERIAL=<SERIAL>` set. Cases:<br>- phone absent; the USB serial or another endpoint reported; the IPv4 NCM endpoint;<br>- a 4.9 kernel or the M0 DTB at the endpoint (refused before `adb root`, no read);<br>- no root; identity, `adb root`, then dumps; another boot after `adb root`; adbd already root (no `adb root`);<br>- a normal series: helper without `-Root`, every adb call pinned, identity and boot id, the five-minute sample, usable samples and the interrupt rate, statuses, no kmsg text on the terminal;<br>- kernel, boot id, uid or model changing mid-run (only the reads before the change happen);<br>- `cache_dropped` leads, coverage gaps, a mailbox storm, samples without interrupt rows, with a modem_state error or cut off;<br>- dumps without records, cat failing;<br>- the collection budget, and waits capped to it;<br>- restarted series; bad run directories; a missing helper;<br>- (R12) samples without an mcu_ipc row, a decreasing count (invalid pairs), intervals touching a non-ONLINE sample; TERM and INT while waiting and TERM during discovery (exit within 1 s, only the own endpoint disconnected, partial summary) ; R13: identity and `adb root` on `-t 5`, the post-root check on the reacquired `-t 6`, no transport id refused, a helper that connected and then failed (its endpoint disconnected and logged), exactly 1000/s warned and 999.98/s not ; R14: TERM during the post-root reconnect (it settles before the disconnect; the messages still reach the terminal); R17 S80: a helper that ignores TERM past a 2 s discovery deadline, a TERM to the collector with such a child, a helper with a child: hard escalation and the whole tree cleaned up within bounds | **PASS 113 checks** (gekko, PC Git Bash); `modem-m1-dumps-mutants.sh` **68/68 killed (Linux), 69/69 (Windows)**; with the real `romram-adb.ps1` and no trial phone: refused, rc 1, no adb command |
| vehicle `modem-nvcheck-test.c` (rom-ram, R1): the NV guard `romram-nvcheck.h` on synthetic files against an independent reference (lengths 0 to the 1 MiB limit, odd lengths, every bit flip of a small file, 1500 random files, truncations); runs in every MODEM build | **PASS 2,639 checks**; `modem-nvcheck-mutants.sh` **14/14 caught** |
| vehicle `modem-nvref-test.c` (rom-ram, R2 S6): the NV reference barrier `romram-nvref.h` on synthetic files. It covers every byte of the record (changed or NUL), stray padding bytes, uppercase hex, a leading zero, 13 digits, another version, a one-byte change at 8 positions of a 1 MiB file (first half included), the size ±1, a record one block early, unaligned/tiny partitions, and an all-zero NV that passes rild's checksum but fails the reference. In every MODEM build it also checks that the wrapper's own record is byte-identical | **PASS 444 checks** (447 in the builds); `modem-nvref-mutants.sh` **14/14 caught** |

Build: `make O=/mnt/ssd/modem1-out ARCH=arm64 LLVM=-18`, config `crownlte-modem1.config`
(= `crownlte-int14.config` + `SEC_MODEM_SS310AP`, `MCU_IPC`, `SHM_IPC`; olddefconfig identical).
**W=1: 0 warnings** on every changed file: `drivers/misc/modem_v1/*`, `drivers/misc/mcu_ipc/*`,
`pmucal_cp.c`, `pmucal_rae.c` (R1: two non-kernel-doc `/**` openers fixed), `cal-if.c`. Image rc 0,
0 warnings.

## 8. DTBs, ramdisks, packs

| Artifact (fix round 8) | sha256 |
|---|---|
| Image (`bcc34d087`) | `57b672416705af2210761d42a2aa89f897d05be92e816a4ea78b1e486184c6e7` |
| config `crownlte-modem1.config` (unchanged) | `290b95f7c5ef3afba0f88d3c240d2cb51e6cc72eb25d07ddecb2e345f718f06b` |
| DTB `romram-v23a-modem-m0` (unchanged since R5) | `52ef86eb72c1e88edce5083dec9b354e56b54c2c99922e5c067ef0157f0b3577` |
| DTB `romram-v23a-modem-m1` (unchanged since R5; G-CP) | `716976f56e272e9f3c66ce00883a4794ee13338bb0bc11767741244b1c163255` |
| ramdisk build-70 (MODEM=m0, rom-ram `fd71519`) | `321a196112d42064cb7923972024652e18c517fbf93f1c29542ecc2f6f710dc8` |
| ramdisk build-71 (MODEM=m1, rom-ram `fd71519`) | `50ac1e9099d42b70ebe24cfa61089332338af79984b04d328dd25658fe5eabcb` |
| pack `modem-m0-r8` recovery.img | `d8aca0f2bdc91f360d19ef38d0d21380351f7aac71eb0eda361229652099c1a1` |
| pack `modem-m0-r8` manifest.json | `ca8c504ffe220d02b5f1c6be2afb3a1f77f3a847b8b6481238893736a9b534cc` |
| pack `modem-m1-r8` recovery.img (**do not run until modem-m0-r8 passed (warm, NV guard passing) and Sol approved M1 incl. round 8; only through `modem-m1-run.sh`**) | `e192913111eb47ed65f1e1c9f13110a6d4f80fa4f316791d3c640a94523657a0` |
| pack `modem-m1-r8` manifest.json | `79616b987a4775634d2a791bf38cf05bd106ab73799b3e533f951ac83d3c7de6` |
| `modem-m1-r8/modem-m1-run.sh` (round 18c, rom-ram `6df482a`; round 18b `3fcaf2f2` kept as `modem-m1-run.sh.r18b`, round 18 `8735ca5a` as `modem-m1-run.sh.r18`, round 17b `7bf6f5ab` as `modem-m1-run.sh.r17b`, round 17 `69be8727` as `modem-m1-run.sh.r17`, round 14 `658f29ce` as `modem-m1-run.sh.r16`; not in the pack's `SHA256SUMS`) | `d6204cda3d52cbfb4a0df9806df9fc5019383d633e66cc8f78accb5bbe98a84f` |
| `modem-m1-r8/modem-m1-make-record.sh` (round 18, rom-ram `5f28c1d`; the record writer for tests, not an operational tool) | `1c3e8210799fbc143e26ea6bbe710081ab1b03e399d5afe65d8bafb17b87532b` |
| `modem-m1-r8/modem-m1-dumps.sh` (round 17, rom-ram `7497da7`; round 14 `72ce9a08` kept as `modem-m1-dumps.sh.r16`; not in the pack's `SHA256SUMS`) | `d19f62f4aa2cc3fa584ad6368fb24945f4c2f56af27e67f67f9fba70527779e5` |
| PC `C:\Users\Patrick\tools\run-trial.sh` (round 18c, rom-ram `6a896c9`; round 18b `7474f2b9` kept as `run-trial.sh.bak-20261121-r18c`; earlier rounds as `.bak-20261121-r18b` / `.bak-20261120-r18` / `.bak-20261120-r17b` / `.bak-20261120-r17` / `.bak-20261120-r16` / `.bak-20261119-r15` / `.bak-20261119-r14`) | `2d3bf15a1980bc8266b08513c8acda07ab675d0abb0bb45c06c1e4fae3592296` |
| PC `C:\Users\Patrick\tools\restore-after-hang.sh` (round 18c, rom-ram `6a896c9`; round 18b `6af35035` kept as `restore-after-hang.sh.bak-20261121-r18c`; earlier rounds as `.bak-20261121-r18b` / `.bak-20261120-r18` / `.bak-20261120-r17b` / `.bak-20261120-r17` / `.bak-20261120-r16` / `.bak-20261119-r15` / `.bak-20261119-r14`) | `6e2c6c532732f1c695f5c5e11251f20423067c5e6af69bb4903a6462ae9d302f` |
| PC `C:\Users\Patrick\tools\rt-journal.sh` (round 18c, rom-ram `6a896c9`; round 18b `2345d7d3` kept as `rt-journal.sh.bak-20261121-r18c`; earlier rounds as `.bak-20261121-r18b` / `.bak-20261120-r18` / `.bak-20261120-r17b` / `.bak-20261120-r17` / `.bak-20261120-r16` / `.bak-20261119-r15` / `.bak-20261119-r14`) | `b2ba3de8d01e29c37ae7fa3dc8ad2ad628ba60edfee8c21b800e267cd2cabb2d` |
| PC `C:\Users\Patrick\tools\rt-op.sh` (round 18c, rom-ram `6a896c9`; round 18b `a78d3c36` kept as `rt-op.sh.bak-20261121-r18c`; earlier rounds as `.bak-20261121-r18b` / `.bak-20261120-r18` / `.bak-20261120-r17b` / `.bak-20261120-r17` / `.bak-20261120-r16` / `.bak-20261119-r15` / `.bak-20261119-r14`) | `5b0c5eab54b0d041e71edd6ba3cf7c45b5481d1d06da0d9c7fbc3a4fe96859be` |
| PC `C:\Users\Patrick\tools\capture-launcher.ps1` (round 18b, rom-ram `2d00267`; round 18 `08128e0e` kept as `capture-launcher.ps1.bak-20261121-r18b`; pinned in run-trial.sh) | `5b9b0ca8ce499e08f2493125bb3b43b46d5f03d581f742919b26071468d2d638` |
| superseded `modem-m0-r7` / `modem-m1-r7` recovery.img (round 7: Image `d0fd3f37`, build-68/69 `6afc61d5`/`19c182d7`; modem-m0-r7 ran on 2026-11-19: warm PASS, F1 at about 574 s) | `eccba0fd...` / `ebf5e474...` |
| superseded `modem-m0-r6` / `modem-m1-r6` recovery.img (round 6: Image `a32242fa`, build-57/58 `4e87489d`/`63ae585c`; modem-m0-r6 ran on 2026-11-19: warm PASS, F1) | `3b432419...` / `e4635e02...` |
| superseded `modem-m0-r5` / `modem-m1-r5` recovery.img (round 5: Image `f53199ca`, build-55/56 `326e4ccd`/`88ce8f0a`; modem-m0-r5 ran on 2026-11-19: PASS except #12) | `81152619...` / `d002a292...` |
| superseded `modem-m0` / `modem-m1` recovery.img (round 2: Image `3943f87b`, DTBs `f3463879`/`6cb7a364`, build-66/67 `8a46f0b4`/`f45a84b6`; modem-m0 ran on 2026-11-19: FAIL, safe) | `c9fd2d0b...` / `5aa48ac5...` |
| superseded `modem-m0-s2` / `modem-m1-s2` recovery.img (round 1: Image `0091b20e`, build-63/64) | `81e383d9...` / `9b54c28f...` |
| superseded `modem-m0-s1` / `modem-m1-s1` recovery.img (round 0: Image `24348132`, build-61/62) | `5ea23b8f...` / `b2177522...` |

- The M0 and M1 DTBs differ only in the gate flag and `/model`.
- Ramdisks: rom-ram `modem-m0m1` `fd71519` (round 2: `1712210`; R5 and R6 change only `/init`; R7
  changes /init, modem-check.sh and (m0) modem-m0-probe; R8 changes /init and modem-check.sh), built
  with build-41's settings (`DEADLINE=600 ADB=1
  ADB_ROOT=1 EFS_RO_DIR=a5 SHUB_S2=1 AUDIO_A5=1`) plus `MODEM`. With `MODEM` unset, the same source
  rebuilds build-41 byte-identical (`9c899d79`; re-checked in R1, R2, R5, R6, R7 and R8).
- Packs: shim `bbea9590`, parent `a8198be0`, restore RECOVERY `8763860c`, 68,149,248 bytes, the
  last 1 MiB zero (the NV reference record goes in the last 4 KiB); loaders m0 `3d2c9512`, m1
  `18c26e16` (R7: `8efef611`, `fa020ca0`; R6: `c311f158`, `7c8d288b`; R5: `f42da829`, `a2a2fbb6`; round 2: `acb5e987`, `8fb86496`).
- R8 packs unpacked against R7: the same (DTBs unchanged; Image and ramdisk changed; the loader
  also carries its build date; shim commit and config unchanged).
- R7 packs unpacked against R6: the same as R6 against R5 (DTBs unchanged; Image and ramdisk
  changed; the loader also carries its build date; shim commit and config unchanged).
- R6 packs unpacked against R5: the same, with the DTBs unchanged (Image and ramdisk changed; the
  loader also carries its build date); shim commit and config unchanged.
- R5 packs unpacked against round 2: the boot.img ramdisk, second and dt sections are identical;
  the header differs only in the kernel size and id; the loader holds the new Image, DTB and ramdisk
  (none of the old ones) and otherwise differs only in its build date string and the addresses
  that depend on the blob sizes.
- PC copies are in `C:\Users\Patrick\tools\trial-romram-20261104\modem-m0-r8\` and `modem-m1-r8\`,
  each with `PROVENANCE.txt` and `SHA256SUMS`, verified on the PC. modem-m1-r8 also has the
  `DO-NOT-RUN-...txt` marker. The r7 packs stay in `modem-m0-r7\` (with the run's captures) and
  `modem-m1-r7\`, and in `pack-romram-modem-*-r7` on gekko, each with `SUPERSEDED.txt`. The r6 packs stay in `modem-m0-r6\` (with the run's captures) and
  `modem-m1-r6\`, and in `pack-romram-modem-*-r6` on gekko, each with `SUPERSEDED.txt`. The r5 packs stay in `modem-m0-r5\` (with the run's captures) and
  `modem-m1-r5\`, and in `pack-romram-modem-*-r5` on gekko, each with `SUPERSEDED.txt`.
- `modem-m1-r8\` also holds `modem-m1-run.sh`, the only way to run M1 (section 10.1). It checks the
  pack against its own `SHA256SUMS` and hard-codes no pack hash. Round 11 changed it (capture,
  serial pinning); the pack files and `SHA256SUMS` are unchanged.
- (R10) `modem-m1-r8\` also holds `modem-m1-dumps.sh`, the pinned kmsg dumps and samples of the
  RUN-SHEET M1 step 4. Adding it changed no pack file and no `SHA256SUMS`.
- The round-2 packs stay in `modem-m0\` (with the 2026-11-19 run's captures) and `modem-m1\`, and in
  `pack-romram-modem-m0`/`-m1` on gekko, each with `SUPERSEDED.txt`.
- The round-0 and round-1 packs are in `modem-m0-s1\`, `modem-m1-s1\`, `modem-m0-s2\` and
  `modem-m1-s2\` there (and `pack-romram-modem-*-s1/-s2` on gekko), each with `SUPERSEDED.txt`; the
  m1 copies keep their markers.

**Vehicle (MODEM=m0|m1):**
- PID1 copies the phone's own **EFS** partition into a private RAM tmpfs. Before the copy it checks
  the GPT PARTNAME is unique and that BLKROGET is 1 (BLKROSET=1 on every sd* node, as build-41), and
  opens it O_RDONLY.
- It hashes the copy, attaches it to a **read-only loop**, re-hashes it through the loop and mounts
  it **ext4 ro,noload** on `/mnt/vendor/efs`. The vendor bind gives `/efs` the same mount.
- The copy holds `factory.prop` and `nv_data.bin` (D4). Only its size and sha256 are logged.
- M1 adds **RADIO** the same way, exposed as the container node `by-name/RADIO` (0440 root:radio),
  the path cbd opens.
- The method is TEE T2's `rr_t2_efs()` with the FRP copy's third read. Any failure ends the ROM
  stage, so cbd never runs on the real EFS.
- The EFS_RO list is only checked against the copy and feeds the kernel calibration. Its file bytes
  are not packed. R5: for the copy's root only the type and the mode are compared (the vendor rc
  sets its owner at every boot; M0 HW showed system:radio). R6: the K-fed calibration files are
  compared by type, owner, mode and size (4.9 rewrites their content); every other entry in full;
  every rejected entry is named with a reason class; the calibration import runs only after a
  passing check.
- R1: the **NV guard** (`romram-nvcheck.h`, section 10.1) runs rild's own `nv_data.bin` check on
  the copy right after the EFS mount.
  - M1: a failure ends the stage before RADIO exists, so no CP boots
    (`modem: NV guard FAIL: ... RADIO withheld, M1 stops here`).
  - M0: logged only (`modem: NV guard (M0, log only): nv_data.bin passes|FAILS rild's NV check`),
    so M0 shows the M1 verdict on the real copy.
  - The log carries the verdict and a reason class; no length, sum or byte.
- R2: **the NV reference barrier** (M1 only, `romram-nvref.h`, section 10.1). After the NV guard and
  before RADIO exists, PID1 reads the record that `modem-m1-run.sh` put in the last 4 KiB of the
  RECOVERY partition. It compares the size and sha256 of the copy's whole `nv_data.bin` with it and
  ends the stage on anything but an exact match (`modem: NV reference FAIL (<reason>)`). The M0
  build has no reference reader.
- R1: `modem-check.sh boot|late m0|m1` (S5).
  - It requires `/mnt/vendor/efs` and `/efs` to be one read-only loop ext4 mount, and creating a
    file and a directory on each to fail with EROFS.
  - It enforces the per-stage values (section 9) and counts the NV fallback lines (never printed).
  - M1 adds `crownlte_modem_nv_watch` (`modem-check.sh nv m1`, every 30 s, `reboot_on_failure`): any
    NV fallback line ends M1 at once. It is detection only (it starts after the CP booted), not the
    barrier.
  - R2 S7: a failed capture, or one without logcat's `beginning of main` header or the script's own
    kmsg line, is "blind". It FAILs the check and ends the watch instead of counting as 0.

## 9. PASS criteria, line by line against LOG49

The kernel lines below are from this port (`mif:` prefix as 4.9); LOG49 references show the 4.9
equivalent where one exists.

### M0 (read-only discovery; G-CP closed; no RADIO in the vehicle)

| # | Expected on 6.12 (M0) | LOG49 / 4.9 | PASS rule |
|---|---|---|---|
| 1 | `shm_ipc: modem_if reserved: paddr=0xf0000000 size=0x9200000 no-map` and (R5) `shm_ipc: cp_ram_logging reserved: paddr=0x00000000f9200000 size=0x0000000002000000 no-map, never mapped (D10)` | 4.9 probe (sec_log: `paddr=4026531840, t_size=153092096`; cplog `paddr=4179623936, t_size=33554432`) | present, these values |
| 2 | (R6: the exact warm and cold sequences, the INCONCLUSIVE rule and the M1 qualification (R8: a warm modem-m0-r8 PASS with the NV guard passing) are in the RUN-SHEET M0 verdict) R5, the variant seen on this phone after a warm reboot from 4.9 (`use_cp_memory_map=1`): `CP memory map verification: PASS!`, `table_id_ver: MEM, version byte 0x30`, `bin_count: 5`, `cp dram_size: 0x07900000`, `ext_mem_size: 0x01900000`, `VSS: 0x07900000: 0x00700000`, `IPC: 0x08000000: 0x00500000`, `ZMC: 0x08500000: 0x00B00000`, `VSS PARAM: 0x09000000: 0x00200000`, `LOG: 0x09200000: 0x02000000 (in the cp_ram_logging reservation, not mapped: D10)`; then `paddr=0xF0000000, total_size=0x09200000, ipc_off=0x08000000, ipc_size=0x00500000, cp_size=0x07900000, vss_size=0x00700000` and `zmb_off=0x08500000, zmb_size=0x00B00000`. After a cold boot instead: `CP memory map: no MEM table (cold boot), DT sizes` and the same last two lines. Never a `CP memory map: bin ...` line (it names the failing bin and check) | 4.9 sec_log 2026-11-19 (same table, `PASS!`, the same paddr/size lines plus 4.9's acpm line) | the warm variant with exactly these values (or the cold variant with the same last two lines); record which |
| 3 | `mcu_ipc: mcu_ipc_cp: mcu_ipc probe done (disarmed, clock held, irq N not requested yet)` | 4.9 armed at probe | present |
| 4 | `mif: ss310ap_init_modemctl_device: G-CP closed: CP_FAIL/CP_WDT and the mailbox stay unrequested (M0 read-only discovery)` | 4.9 requested them | present |
| 5 | `discovery (read only): G-CP closed (M0), ds_detect 1, board_rev 28, CP memory map table found (warm)` (R5: `absent (DT sizes)` after a cold boot) | LOG49:703 (`model_info-system_rev: 028`), :1226 (`sys_rev:28`) | board_rev 28 |
| 6 | `discovery: PMU+0x0038 CP_STAT = 0x00000001`, `PMU+0x0504 RESET_SEQUENCER_STATUS = 0x00000000`, 0x280/0x284/0x1320-0x1338 values | LOG49:946 (`RESET_SEQUENCER_STATUS = 0x00000000` before init); `suspend-s0.md:238` (CP_STAT 0x1) | CP_STAT 0x1, status 0x0 |
| 7 | `discovery: CP_CTRL_NS (SMC READ_CTRL) = 0x........ status 0`, same for `CP_CTRL_S` | LOG49:950,952 (the 4.9 values after init: 0x002016a2 / 0x00000008) | status 0 (EL3 answers); no SError |
| 8 | `discovery: cal_cp_status (...) = 0`, `GICD 0x10101238 = ... (bit 28 0)` | LOG49:946,954 (bit 28 set only after init) | status 0 |
| 9 | `mcu_ipc ... snapshot: MCUCTLR ... INTMSR0 ...`, 8 `ISSRxx..yy` lines; `discovery: mailbox writes refused so far: 0` | 4.9 reached the mailbox at probe | readable, no hang, 0 refused |
| 10 | `mif: modem_probe: mif_sipc5: --- G-CP closed, read-only discovery (M0)` | - | present |
| 11 | vehicle: `modem: EFS RAM copy on read-only loopN, ext4 ro,noload at /mnt/vendor/efs: bytes=20971520 sha256=<h>` | - | present; `<h>` recorded for this run (R7, S10: not compared across runs; 4.9 rewrites EFS whenever it runs in between) |
| 12 | vehicle: `modem: efs-ro list: 24 files match the whole-EFS copy (sha ok; 2 live calibration files by type, owner, mode and size)`, then `efs-ro: kernel cal fed 2 of 2, import sealed` (R6: only after a passing check) | - | present (R6: required; a `list line <n> rejected ... (copy check: <reason>)` line is a finding to report and the run is not a PASS) |
| 13 | `modem-check[boot]` (R1, all enforced, each failure a `FAIL <reason>` line):<br>- `mount /mnt/vendor/efs` and `mount /efs` both `/dev/block/loopN ext4 ro,...` on the same loop and file system, `loopN: ro=1`;<br>- `ok create in ... refused: EROFS` and `ok mkdir in ... refused: EROFS` for both aliases;<br>- `factory.prop`/`nv_data.bin present`;<br>- `ds_detect=2 simslotcount=2`, `modem_state=OFFLINE`, all 11 nodes, `rmnet: 8 interfaces`, `by-name/RADIO: absent`;<br>- `NV fallback lines in logcat/kmsg: 0` (R2: a failed or empty capture is `FAIL NV fallback lines cannot be counted (blind-...)`);<br>- `PASS` | LOG49:1225 (`Dual SIM detect = 2`) | PASS line (no `FAIL`); `ds_detect=2` (factory.prop from the copy) |
| 14 | `modem-m0-probe: ... PASS 41` (11 nodes, 8 rmnet, rmnet0 type 519, the sysfs paths, STATUS 0 before and after, 8 refused ioctls with EPERM, the boot0 write with EPERM, CP_UPLOAD 0) and in kmsg `IOCTL_MODEM_CP_UPLOAD by pid <n>: log only, no panic (D5), text not logged (28 bytes)` (R1: the length only, never the text; R2: the TGID, never the task name; the probe's 512-byte buffer holds a 28-byte string) | 4.9 would panic | PASS; the phone keeps running; the probe's text does not appear in kmsg |
| 15 | one `refused: G-CP closed` line per refused ioctl (from the probe, rild, any cbd attempt) | - | present; no `SECURITY_REQ ... mode=0/2` line, no `CP first Init!`, no `PMUCAL: smc_write` |
| 16 | cbd: `partition path : .../by-name/RADIO` and an open failure; init restarts it (as every int16 trial without a driver) | LOG49:924-932 (TOC lines need RADIO: they move to M1) | cbd reaches no boot ioctl |
| 17 | (corrected after M0 r5) cbd: `shmem: umts_boot0 opened, no INIT_END (G-CP closed)` lines; rild opens `umts_ipc0` only after a CP boot, so no rild line in M0 | LOG49:1567 (INIT_END) | no INIT_END |
| 18 | no SError, no `Unable to handle`, no `mcu_ipc ... not armed: write ... refused` except from the probe's refused paths | - | none, or only from the paths listed |
| 19 | `modem-check[late]` 300 s later: same as #13 | - | PASS |
| 20 | vehicle (R1): `modem: NV guard (M0, log only): nv_data.bin passes rild's NV check (valid)` | rild's own check on 4.9 (section 10.1) | `passes`; `FAILS (<reason>)` blocks M1 (the M1 vehicle would stop at its guard): report the reason class only |
| 21 | (R1) no `CP_UPLOAD` text, no CP boot log text, no `BAD MSG` header bytes in kmsg; (R2) the open/release and refusal lines say `by pid <n>`, never a task name | - | none |

M0 FAIL: any CP power-on line (`CP first Init!`, `PMUCAL: smc_write`, `AP2CP_CFG`), any SError, a
probe FAIL, a CP_UPLOAD panic, EFS not the read-only loop copy, or a `modem-check[...] FAIL` line.
M0 passes but **M1 stays blocked** if #20 says `FAILS`. M0 does not use the M1 NV reference flow
(section 10.1): it is flashed with `run-trial.sh` as before, and its PID1 has no reference reader.

Deviation from DESIGN M0: the owner restricted RADIO to M1. cbd therefore cannot read the TOC in M0,
and the TOC comparison (LOG49:924-932) moves to M1 #2. The probe exercises the refusal paths cbd
would have hit.

### M1 (G-CP armed; RADIO and EFS read-only RAM copies)

(R11, Sol R6 S41) **The M1 PASS list is the checklist C1-C23 in the ROM-RAM RUN-SHEET, section
"M1: verdict"** (rom-ram `modem-m0m1`, `f694334`). It names the exact lines with their LOG49
references, the evidence source and interval of every item, the FAIL list, the order of decision
and the capture-loss rules. It is not copied here, so the two documents cannot disagree.

The former rows #1-#19 of this section (cited in the round sections above) map to it as follows:
- #1 → C1; #2 → C4; #3 → C5; #4 → C6; #5 → C7 (the xmit_bin stages); #6 → C8 (within 1 s);
- #7 → C9; #8 → C10; #9 → C11; #10 → C12; #11 → C13 (within 15 s); #12 → C14; #13 → C15;
- #14 → C16, C18 (two usable samples), C21 (the scheduled teardown) and C22;
- #15 → C2; #16 → C17, C19 and C20 (the NV scan from T_nv0); #17 → C22 (ordered, same boot);
- #18 → the FAIL list; #19 → C3 (`NV validation done`).

## 10. Open questions

1. **Answered (M0 HW, 2026-11-19):** after a warm reboot from 4.9 the MEM table is present
   (`use_cp_memory_map=1`, values in M0 #2; 4.9's sec_log shows the same table). With it, mode 0
   gets `mode | phys_base` = `0xF0000000`, as 4.9. The cold-boot variant (DT sizes) stays
   supported and gives the same windows.
2. Whether EL3 accepts the secure-boot SMC from 6.12 with no TEE daemon running (M1 #6).
3. The mailbox register state left by 4.9 at a warm reboot (M0 #9). The interrupt is not requested
   in M0, so stale status cannot storm.
4. **A failed mode-2 re-init keeps the BOOT window secured**, so cbd's next XMIT_BOOT is refused
   until the next boot. This is conservative and must be tested in M6 (forced crash, cbd restart).
   If EL3 releases the window in such cases, the rule can be relaxed with evidence.
5. ZMB coherency is solved by copying every frame from a WC mapping. M4 measures whether the copy
   costs throughput against 4.9.
6. `samsung,sleep-with-cp-off` is not set in the trial base. Deep sleep is refused while
   `CP_STAT` = 0, as on 4.9; whether `CP_STAT` reads 0 while the CP is online is M5's question.
7. The RFS root and NV write frequency (DESIGN P49-2, deferred by D7) do not matter while EFS is
   read-only (M0-M1).
8. `CONFIG_OPTION_REGION` is "" as on 4.9 (no `PROJECT_REGION`), so `smd4` and `umts_ciq0` are not
   created. Check with the deferred probe P49-4 that 4.9 shows the same node set.
9. DESIGN says `struct modem_firmware` is 32 bytes; it is 28 on 4.9 and here. The ABI test compares
   the compiled layouts, not the design's number.
10. (R6, accepted nits S6/S7) The CP memory map uses 32-bit offsets and the contiguity sum wraps as
    on 4.9; placement is checked in 64 bits against reservations below 4 GiB. The VSS and VPA
    windows are placed as on 4.9 (cp_size, cp + vss + ipc + zmb), not at their bin addresses; the
    two agree for this phone's table (host-tested). A future table where they differ would still be
    inside modem_if (checked) but at another offset than the CP's bin: revisit before voice (M5).
11. (R7, F1) In M0 the telephony framework's `ALLOW_DATA` retry storm against an unavailable radio
    can overflow system_server's JNI weak global table (PowerManagerService frozen-state callbacks
    per wakelock) within the 600 s run. It did in r6 (about 555 s) and r7 (about 574 s, with fewer
    failed requests than r6), so it is expected in most M0 runs; the RUN-SHEET precedence rules
    (R8 S20) say how it is judged. Whether the storm also occurs on 4.9 with the radio off
    (airplane mode) was not measured; in M1 it must stop at ONLINE.
12. (R9, S30) Apply at the next vehicle rebuild: select the live-calibration exemption with the
    importer's strict parse (`sscanf(l, "K %255s %31s%n", ...)` and nothing after it up to the line
    end), so selection and import accept exactly the same lines. Until then the built-ramdisk check
    in `modem-vehicle-check.py` guarantees that no packed list contains a line where they differ.
13. (R12, S46) Make M1's logcat tail observable at the next vehicle rebuild. Today the logd
    contents after the last forwarded `L;` frame are lost at the namespace SIGKILL (0.16 s in M0
    r8, 0.94 s in r7). For build-71 the owner accepted that tail as a recorded, bounded limitation:
    C20-L passes with a tail of 2.0 s or less (RUN-SHEET checklist, C20). The change (option b),
    before the SIGKILL:
    - PID1 stops rild and cbd (SIGSTOP, or a cgroup freeze of the container);
    - it writes a unique tail marker into logcat;
    - it keeps forwarding until that marker has arrived on the serial link;
    - then it kills the namespace.
    The marker's arrival brackets C20-L's end and removes the limitation.

### 10.1 NV, EROFS and RF calibration (Sol R1 question; answered before M1)

**Question.** What do cbd and rild do when an RFS/NV write fails with EROFS, and do they fall back to
creating or sending a default NV? Could the CP run with a default or empty NV in M1/M2, and what
would that mean for the radio?

**Method.** Static analysis of the phone's own vendor `cbd` and `libsec-ril-impl.so` (gekko
`rom-ram/testroot`), plus the 4.9 driver and LOG49. `llvm-objdump-18` was used with a string
cross-reference helper (`/mnt/ssd/modem1-tools/xref.py`: adrp/add pairs resolved to `.rodata`
strings). No phone data was used.

**cbd.** This phone runs `start_shannon310_boot` (LOG49:704-708: "SS310 modem", "boot SHMEM link").
1. It waits for `vendor.cbd.rfs_check_done`, which rild sets after its NV check. It then logs
   `NV validation done` or `TIMEOUT` and continues either way (LOG49:918: `done`).
2. `prepare_boot_args` opens `/mnt/vendor/efs/nv_data.bin` **O_RDONLY** (LOG49:928). It sends the
   file as the NV stage (TOC `NV`, 1 MiB at CP 0x44900000). A read-only EFS does not change this
   path.
3. Only if that open fails (file missing) does it call `create_empty_nv`. That function opens
   O_RDWR|O_CREAT|O_SYNC (0600), writes an 0xFF-filled ("erased") NV of the requested size and
   re-opens the file. On the read-only copy the create
   fails with EROFS and `prepare_boot_args` fails, so **cbd does not boot the CP**. cbd cannot hand
   the CP a default or empty NV on a read-only EFS.
4. `check_nv_file` belongs to the XMM/HSIC boot paths (`hsic_xmit_*`), not the 310 path, and is not
   reached on this phone.
   - Its strings are `nv not exist path = %s create default NV`, `default nv file create fail` and
     `EFS filesystem error - stop cpboot`.
   - It opens `nv_data.bin` O_RDWR. If it were reached, a read-only EFS would make it stop CP boot
     (a `sleep` loop), not send a default.
5. `Send CAL NV`, `Send REG NV` and `Wait CP_REQ_NV_DATA` belong to another boot driver (function
   at 0x42838) that the 310 path does not use.

**rild.** `Nv::CheckNvDataChecksum` calls `Nv::CheckNvDataCheck(0)` before rild releases cbd. The
check on `nv_data.bin`:
- Header at 0x80000: three little-endian u32. The third is the data length L, which must be below
  0x80000.
- Data at 0x80010: the 16-bit sum of its little-endian u16 words. For an odd L, the last word read
  is or'ed with 0xff00.
- The sum must equal the u16 stored right after the data.

If the check fails, rild tries in turn (each step writes `nv_data.bin`):
1. the backup (`.nv_data.bak` and its `%s.md5`): `RestoreNvDataFromBackup`, "Nv restored ...";
2. with no valid backup, "No valid backup data. Create default Nv data" (`Create Def Nv failed` on
   error).

On the read-only copy all of these writes fail with EROFS and the file stays as it is. cbd then
sends that invalid file. Later CP-initiated requests fail the same way: `RFS_NV_RESTORE`, and NV
writes through the RFS channel (`NvBackup backup failed` is expected). The CP keeps running from
the NV image cbd loaded. rild never sends NV content to the CP itself; the CP gets NV only through
cbd's boot stage and its own RFS reads of the same file.

**The second RIL instance (R2).** Both instances run on this dual-SIM phone (vendor
`init.vendor.rilchip.rc`):
- `ril-daemon` (`rild`, `vendor.rild.libpath` = `libsec-ril.so`, which loads `libsec-ril-impl.so`);
- `ril-daemon1` (`rild -c 2`, `vendor.sec.rild.libpath2` = `libsec-ril-dsds.so`, which loads
  `libsec-ril-dsds-impl.so`). It is stopped only when `ro.vendor.multisim.simslotcount=1`, and
  this phone has 2.

Comparison (`/mnt/ssd/modem1-tools/nvcmp.py`): every exported NV/RFS function of the two
`*-impl.so` (92) was disassembled. Addresses were replaced by what they reference (call targets,
strings, GOT relocations, local branch offsets), and the log tag `RILD2` was read as `RILD`.
- 88 functions are identical.
- 2 differ only in normalisation artefacts: a scratch buffer address read as text, and an `adr` to
  the same local offset.
- 2 really differ, and only by leaving code out: the second instance's `Nv::Init` never calls
  `CheckNvDataChecksum`, and its `Nv::BackupNvData` skips the checksum before a backup.

So the second instance has no NV validity, restore or default-NV path at all. Its RFS handling
(`ProcessRfsMessage`, file writes on CP request) is identical and fails with EROFS in the same
way.

**What R1 got wrong.** R1 said that a checksum failure was the only way the CP could get an
invalid NV. That is unsupported. rild's checksum covers only `[0x80000, 0x80010 + L + 2)`. Any
large enough file whose length field is 0 and whose stored sum is 0 passes it, an all-zero file
included (`modem-nvref-test.c` shows it). The checksum shows RIL compatibility, not valid
calibration, and cannot rule out a default NV.

**The barrier (R2 S6): the 4.9 reference.**
- **The reference.** M1 is started only through `modem-m1-run.sh` (PC). On the running 4.9
  phone, right before the trial, it takes the size and sha256 of `nv_data.bin` twice, 10 s apart.
  The two samples must agree. Only these two values leave the phone (owner D7), and they are not
  printed.
- **Delivery.** The wrapper writes a self-checking `CROWNLTE-NVREF-1` record into the last 4 KiB
  of a private copy of `recovery.img` (zero padding in every pack, checked), then runs the
  unchanged `run-trial.sh`. That script flashes, verifies the readback, returns to 4.9 and restores
  the whole RECOVERY partition, which erases the record.
- **Cleanup (R3 S10).** RECOVERY counts as armed from the start of `run-trial.sh`. On every exit,
  interruptions included, the wrapper deletes its patched copy and itself verifies RECOVERY =
  `8763860c…` over adb on 4.9; if it is not, the wrapper restores it (up to 3 times, from the
  checked `bright-recovery.img`). It reports `RECOVERY MAY STILL BE ARMED` and a non-zero status
  until that is verified. The manual restore is in the RUN-SHEET.
- **The check.** Before RADIO exists, PID1 (`romram-nvref.h`) reads that block from its own
  RECOVERY partition read-only (unique GPT name, BLKROGET 1). It compares the size and sha256 of
  the **complete** `nv_data.bin` in the EFS RAM copy with the reference. Anything but an exact
  match ends the stage, so no RADIO, no cbd firmware load and no CP power. The causes are: no
  record (flashed without the wrapper), a malformed record, a failed self-check, another size or
  other content. Only the verdict is logged.
- **What it proves.** The CP gets exactly the NV image the 4.9 modem was running with,
  calibration included.
- **The checksum.** rild's checksum (`romram-nvcheck.h`) stays as a RIL compatibility check: fatal
  in M1, logged in M0.
- **M2 (writable RAM copy, D3).** rild's restore or default path could write the copy there, so
  the same barrier applies before CP power, and the copy must be compared again before any
  write-back (M7).

**RF calibration.**
- The per-unit RF calibration travels in the NV image: cbd sends one NV stage, and the separate
  `CAL NV` logic belongs to another boot driver.
- Whether this Shannon CP refuses to transmit without valid calibration cannot be told from the AP
  binaries: that decision is in the CP firmware.
- It is therefore treated as a **real risk**: a CP on a default, empty or corrupt NV could transmit
  at uncalibrated power levels.

**M1 protections, in order of strength.**
1. **The NV reference match** (above) is the barrier. It acts before RADIO exists, so before any CP
   power.
   - Host test: 444 checks, plus the wrapper's own record in every build. It covers every record
     byte, a one-byte change anywhere in a 1 MiB file, size changes, and the record position.
   - 14/14 mutants are caught.
2. **The NV guard** (rild's checksum) is a RIL compatibility check: fatal in M1, logged in M0
   (M0 #20).
3. **The NV watch** (`modem-check.sh nv m1`) is **detection only**.
   - It starts at `sys.boot_completed` and polls logcat and kmsg every 30 s until the namespace
     teardown kills it (R8 S22; before round 8 it stopped after 18 polls, about 572 s), logging
     each poll. By then cbd has booted the CP, and LTE random access transmits before any
     registration. It cannot prevent a first transmission.
   - It ends M1 early on an rild/cbd NV fallback line, or when either capture is blind (R2 S7).
   - `modem-check[boot|late]` FAIL on the same count (M1 checklist C17/C20; M0 #13 checks it too).
4. The RUN-SHEET rules: SIM slot 1 or no SIM, no calls, never dial emergency numbers, owner present.

**Open questions (before M1 on hardware).**
- **Does this CP need a specific RIL command before it transmits?** Examples: radio power on
  (`RIL_REQUEST_RADIO_POWER`), an airplane-mode state, a SIM-ready condition.
  - If it does, the AP could hold the CP silent while the NV is examined, for example rild stopped
    or airplane mode forced.
  - The AP binaries do not show it: the CP firmware decides whether it scans and attaches on its
    own after boot.
  - Until that is known, the barrier above has to be enough on its own: a CP must never boot on
    any NV but the 4.9 one.
- The barrier proves identity with 4.9's NV, not that 4.9's NV is calibrated: it assumes the 4.9
  phone is a working phone (the owner's daily driver).
- Logcat and kmsg are ring buffers. A fallback line written before the first capture and already
  overwritten would be missed, which is one more reason the watch is not the barrier.

## 11. Run sheet

ROM-RAM `RUN-SHEET.md` section "modem: M0 (unattended) and M1" (rom-ram/src branch `modem-m0m1`).
