# crownlte sensor hub stage S2: vendor lhd + sensors HAL on 6.12

Branch `crownlte-sensors-s2`, from `crownlte-sensors-s1` cf33b94bc (S1 passed on hardware on
2026-11-14, pack ec6f099a). Ramdisk branch `romram-adb-shub` in `rom-ram/src`. Hardware
status (2026-11-14):
- **r12 failed:** the vendor lhd crash-looped on S2 restrictions (see "r12 hardware trial and
  R13").
- **r13 passed** (see "r13 hardware result and R14"). lhd ran once with no restarts; ESW:READY;
  MCU ID 85, firmware 19121600; all 25 hub sensors listed with live data.
- **r14 passed** (~07:27): one session per lhd start, `rpc id 5: 455 followed the pinned blob
  (header 6, blob skip 7 per frame) ... the whole patch, in order`; ESW:READY, fw 19121600;
  resets 0, timeouts 0; live accel; no WARN, BUG or lockdep splat.
- **r15 passed** (~07:38): one session, the whole patch in order, ESW:READY, fw 19121600;
  0 resets and 0 timeouts; live accel; no WARN, BUG or lockdep splat.
- **r16 passed** (~07:51): the normal path is identical to r15. The teardown code only runs on
  driver removal, so the trial did not exercise it.
- **r17 passed** (~08:23): one session, the whole patch in order, ESW:READY, fw 19121600, 0 resets
  and 0 timeouts, live accel, no WARN, BUG, lockdep or `s2_gate` splat. The final restart went
  through the new shutdown gate: pstore shows `bcm_spi_shutdown ++`, `**`, `--`, then
  `reboot: Restarting`, and Lineage came back.
- **r18 is build-only.**

Design: `roadmap/sensors-design.md`, sections 2, 3, 5 (S2)
and 6.

S2 runs the 4.9 sensor stack unchanged above the kernel. The vendor `lhd` powers the BCM47752
through `mcu_power` and `GPS_PWR_EN`, then streams the ESW RAM patch from `/dev/bbd_patch` over
`/dev/ttyBCM` into chip RAM (the same transfer 4.9 makes on every boot). The kernel SSP driver
then initialises the hub, and the vendor sensors HAL reads the sensors through IIO, `/dev/batch_io`
and `/dev/ssp_sensorhub`. The owner decisions of 2026-11-14 are enforced in code, and each
one prints a log line (section 4).

## 1. Commits

Kernel (`crownlte-sensors-s2`):

| Commit | What |
|---|---|
| ee8608b9a `sensorhub: verbatim import of the 4.9 BCM47752 SSP/BBD built set (not built)` | provenance: the files of the 4.9 build that 4.9 compiled, plus `q_os/bbd_patch_file_crown.h` (sha256 27defc4f...596c4). `bcm_gps_mem.c` and unbuilt variants are not imported |
| 016464e2f `iio: buffer: opt-in 4.9 SSP record layout` | `CONFIG_IIO_SSP_LEGACY_LAYOUT` + `iio_device_set_ssp_legacy_layout()`: for flagged devices only, an empty scan mask with `scan_timestamp` is accepted and the record gets no final `ALIGN()` |
| eeda7f277 `gps: crownlte GPS_PWR_EN writes through the in-kernel claimant` | DT `samsung,gps-pwr-en-claimant-gated`, `crownlte_gps_pwr_en_user_gate()` |
| 037acb37b `sensorhub: crownlte BCM47752 stage S2` | the 6.12 adaptation, the S2 glue `crownlte_shub_s2.c`, guards G1-G8, Kbuild |
| 2d85cde0d `arm64: dts: crownlte: ROM-RAM int7 + sensor hub S2 DTB` | `exynos9810-crownlte-romram-shub-s2.dtsi` + the trial DTS |
| e00737504 `arm64: configs: crownlte sensor hub S2 kernel config` | `crownlte-shub-s2.config` = S1 config + `crownlte_shub_s2.fragment` |
| c38b8f945 `sensorhub: S2: undo the ttyBCM IRQ wake only if it was enabled` | no "Unbalanced IRQ wake" WARN on lhd close |
| f84eca617 `sensorhub: S2: do not log the accel calibration values` | device data stays out of the log |
| 14abe88b0 | `Documentation: crownlte sensor hub stage S2` |
| d8e51c1a5 `sensorhub: S2: bounded LHD:STOP reset info (Sol R1 #1)` | the reset info is always terminated; bounded writers and readers under one lock |
| 7bda7115e `sensorhub: S2: trusted lhd only, ttyBCM TX policy, serialised SSI (Sol R1 #2-#4)` | `xfer_lock` + quiesced open/close; hub nodes only for the pinned lhd; TX policy on `/dev/ttyBCM` writes; `IRQF_NO_AUTOEN` and probe order |
| 9f392ecc5 `tools/testing: crownlte sensor hub ttyBCM TX policy host test` | `tools/testing/crownlte/shub-tlf-test.sh`, 17 cases, all PASS |
| 1eedd0a62 | `Documentation: crownlte sensor hub S2 after Sol R1` |
| 21c5f192f `sensorhub: S2: setup-task authorisation, bound lhd, bounded TX writer (Sol R2)` | Sol R2 #2, #3, #4; patch-content measure/enforce mode |
| ec01a6e65 `tools/testing: crownlte TX policy test: split ESC and ring capacity (Sol R2 #3)` | the R2 #3 case and an exhaustive split/ring test (30,752 cases) |
| 9ae4ec1a9 | `Documentation: crownlte sensor hub S2 after Sol R2` |
| 7e2069004 `yama: read-only accessor for the ptrace scope` | `include/linux/yama.h` `yama_ptrace_scope()` |
| 31ef1ee78 `sensorhub: S2: ptrace scope lock, exec-bound authorisation, tail compare (Sol R3)` | Sol R3 #1, #2, #3; `CONFIG_SECURITY_YAMA=y` |
| e24064142 `tools/testing: crownlte TX policy test: patch-content compare (Sol R3 #3)` | 12 compare cases incl. the short tail |
| 44bdbbb0e | `Documentation: crownlte sensor hub S2 after Sol R3` |
| 509cd6280 `sensorhub: S2: hub sessions; retire a dead lhd execution (Sol R4)` | per-execution sessions, per-file session references, dead-execution retirement with transport reset |
| 36a89a9da `tools/testing: crownlte hub session lifecycle (Sol R4)` | 24-step session lifecycle test |
| a3775d6a0 | `Documentation: crownlte sensor hub S2 after Sol R4` |
| 21072b325 `sensorhub: S2: bounded worker, mm-based liveness, full session cleanup (Sol R5)` | Sol R5 #1-#5 |
| 0e5c2cb9a `tools/testing: crownlte hub session liveness (Sol R5 #2)` | 15-step liveness test incl. exec + CLONE_VM |
| 430b72cdc `sensorhub: S2: /sys/bbd stores hold the session (Sol R5 #4, sysfs side)` | `crownlte_shub_s2_io_hold()`; 5-step host test |
| f81364ac3 | `Documentation: crownlte sensor hub S2 after Sol R5` |
| b9b4c7a85 `sensorhub: S2: hub resets bound to the session generation; patch poll waits (Sol R6)` | Sol R6 #1, #2 |
| 39cbcb2aa `tools/testing: crownlte hub reset vs session change model (Sol R6 #1)` | exhaustive interleaving model of the reset protocol |
| 1a2a62589 | `Documentation: crownlte sensor hub S2 after Sol R6` |
| b80f55fcd `sensorhub: S2: gated MCU-ready completion, poll order, no old-session leftovers (Sol R7)` | Sol R7 #1, #2 and the audit fixes |
| 278f31e90 `tools/testing: crownlte MCU-ready completion vs session change model (Sol R7 #1)` | interleaving model incl. the 4-failure give-up |
| 86aab1de6 | `Documentation: crownlte sensor hub S2 after Sol R7` |
| 6ab08f5d3 `sensorhub: S2: request ownership, big-data results, RX link resets (Sol R8)` | Sol R8 S1-S4 and the request-protocol fixes around S1 |
| 37f334c84 `tools/testing: crownlte request ownership, RX reliable sequence, big-data cursor (Sol R8)` | S1 ownership model, S3 decoder test, S4 cursor test |
| 7f0991015 | `Documentation: crownlte sensor hub S2 after Sol R8` |
| 3a23d7e68 `sensorhub: S2: full-enqueue writes, unmatched-answer resync, real power-on, atomic RX reset (Sol R9)` | Sol R9 S1-S4 |
| f379193ec | `Documentation: crownlte sensor hub S2 after Sol R9` |
| b1d1ae577 `sensorhub: S2: validate READ answer length; serialise the ESW:READY reset with RX (X1, X2)` | the two rare paths left open after R9 |
| 9aca881ef | `Documentation: crownlte sensor hub S2: X1, X2` |
| 3c2e34979 `sensorhub: S2: assembler reset on READ skip; sticky link-reset-owed (Sol R10)` | Sol R10 S1, S2 + host test |
| 641dcbaba | `Documentation: crownlte sensor hub S2 after Sol R10` |
| c22818523 `sensorhub: S2: one power-op section for rail, settle and link reset (Sol R11)` | Sol R11 S1 + race model |
| d2eaf0ace | `Documentation: crownlte sensor hub S2 after Sol R11` (Sol R12: APPROVED) |
| 66d260245 `sensorhub: S2: vendor lhd compatibility after the r12 hardware trial (R13)` | F1-F5 below |
| 251d98389 | `Documentation: crownlte sensor hub S2 after the r12 hardware trial` |
| 76360674d `sensorhub: S2: deferred reset retry, persistent sysfs session, window snapshot, rpc-5 patch measure (Sol R13, r13 log)` | Sol R13 S1-S3 + the r13 log observations |
| 9ff63b014 | `Documentation: crownlte sensor hub S2 after Sol R13 and the r13 hardware run` |
| 1996bf942 `sensorhub: S2: one reset mutex for deferred resets; pin hand-over after a successful open (Sol R14)` | Sol R14 S1-S4 + model |
| d931eae6a | `Documentation: crownlte sensor hub S2 after Sol R14 and the r14 hardware run` |
| 404b59450 `sensorhub: S2: terminal hub-stack teardown on removal; no re-probe over live state (Sol R15)` | Sol R15-S1 + teardown order model |
| 9869289c8 | `Documentation: crownlte sensor hub S2 after Sol R15` |
| 312a88a43 `sensorhub: S2: hub-stack teardown gate; retryable failed probe (Sol R16)` | Sol R16 S1-S4 + teardown-gate model |
| 39ddf4d88, 65f2f39ee | `Documentation: crownlte sensor hub S2 after Sol R16 and the r16 hardware run`; `... the shutdown closes the teardown gate at every restart` |
| 8bcc6bb1a `sensorhub: S2: enable_irq=0 drains the debug work outside ssp_enable_mutex (Sol R17)` | Sol R17-S1 + model + the synchronous-wait audit |
| (this file, R18) | `Documentation: crownlte sensor hub S2 after Sol R17 and the r17 hardware run` |

Ramdisk (`rom-ram/src`, branch `romram-adb-shub` from `romram-adb` 750d9fb): ca375b9 `romram
SHUB_S2: lhd/lhd.conf pins and the sensor hub calibration feed`; 4d006cc `romram SHUB_S2: hand
the pinned lhd identity to the kernel (Sol R1 #3a)`; dc36070 `romram SHUB_S2: global pid 1
authorises the setup task (Sol R2 #2)`; 32396aa `romram SHUB_S2: Yama ptrace_scope 2 before
Android starts (Sol R3 #1)`.

### Owner decision and Sol R3

Owner decision (2026-11-14): the hub follows the same rule as 4.9. Only the checksum-verified
vendor lhd, launched by the trusted setup, may talk to the hub, through the transport checks and
size limits (G10); command meanings stay unclassified. Sol R3 accepted that, the setup_task
handoff and pid lifetime, and the bounded TX ring path, and returned:

| # | Finding | Fix |
|---|---|---|
| 1 HIGH | Protection began only at lhd's first hub open; same-uid gpsd/gllogd could attach to a dumpable lhd before that, and the dumpability change raced with ptrace admission | Yama, system-wide from before Android: the real init writes `kernel.yama.ptrace_scope = 2` right before `clone()` creates the Android container (`init.c` `shub_lock_ptrace()`). Yama then decides every PTRACE_MODE_ATTACH access inside ptrace admission, for every lhd start and re-exec. `CONFIG_SECURITY_YAMA=y` (it was already in `CONFIG_LSM`). The driver refuses `setup_task`, every hub open and every hub I/O while the scope is < 2 (`s2_ptrace_locked()`), so a missing lock fails closed. The untraced check and non-dumpable stay as extra layers. Section 4, "ptrace model" |
| 2 HIGH | Authorisation survived exec (same TGID) | Bound to the execution instance: the opener's `mm` is recorded and `mmgrab`'d (its address cannot be reused while held), and exec always replaces the `mm`. Opens and I/O require the same `mm`. Every I/O also re-checks that the executable is still the pinned inode on a read-only mount. A pinned re-exec is authorised again only after all nodes of the old execution are closed, under the full open checks |
| 3 MEDIUM | Enforce mode rejected valid short tails (`k + 16 < n` even after the header was learned) | `bbd_blob_follow()` (`bbd_rpc_lh.c`): header discovery needs >= 16 data bytes; after that, any positive data length that stays inside the blob is compared. Used by `bbd_dlw_account()`. 12 host cases, including the 24-byte (16 + 8) tail; re-imposing the old minimum fails 2 of them |

### Sol R4

Sol R4 confirmed the three R3 fixes and raised one finding:

| # | Finding | Fix |
|---|---|---|
| 1 MEDIUM | A restart stayed blocked after the old execution died if one of its descriptors survived elsewhere (e.g. lhd's vfork/exec child inherited it). The global open count stayed positive, and init's replacement lhd got EPERM forever; mmgrab() does not detect death | Hub sessions (section 4, "Hub sessions"). Each open file holds its session, and a dead execution's session is retired by the next legitimate lhd open or by a 1 s watchdog. Retirement quiesces and resets the whole transport and the BBD state first. Stale files stay refused, report POLLERR, and their release touches nothing of the current session. The core logic is pure (`crownlte_shub_session.h`) and host-tested in 24 steps |

### Sol R5

Sol R5 on 509cd6280 agreed that the per-file references and the serialised stale release fix the
original count corruption, and returned:

| # | Finding | Fix (21072b325, 430b72cdc) |
|---|---|---|
| 1 HIGH | Retirement could hang in `cancel_work_sync()`: with lhd's read ring full, `bcm_ssi_rx()` returns -2, and the worker looped while HOST_REQ stayed high without rechecking `busy` | `bcm_gps_spi.c` `bcm_rxtx_work_func()`: each pass first checks `busy` (cleared before every `cancel_work_sync()`) and leaves between SSI transactions. A run does at most `BCM_WORK_MAX_PASSES` (64) passes, then requeues itself while open and not suspending. -2 pauses RX (`rx_stalled`): the worker stops reading, still drains TX, and leaves the level-high IRQ disabled. `bcm_spi_read()` clears the flag after consuming data and queues `rx_work`. The worker rechecks the free space after setting the flag (`smp_mb__after_atomic()`, pairs with the `atomic_xchg()` in read), so a read that emptied the ring just before cannot be missed |
| 2 MEDIUM | Death missed when lhd exec'd while a separate CLONE_VM child kept the old `mm` (`mm_users` > 0, thread group present) | `crownlte_shub_s2.c` `s2_session_dead()`: alive only while some thread of the owning thread group, not `PF_EXITING`, still runs on the recorded `mm` (`for_each_thread()` under RCU). The decision is the pure `shub_sess_alive()` in `crownlte_shub_session.h`, host-tested in 15 steps. Other users of the `mm` never keep the session alive |
| 3 MEDIUM | `on_mcu_ready(false)` did not cancel or serialise queued MCU-ready work, which could later `ssp_enable(true)` and queue init traffic after the rings and relay were cleared | `bbd_session_retired()` (`bbd.c`) first calls `ssp_bbd_session_retired()` (`ssp_bbd.c`). That function wakes pending transfers, then under `comm_mutex` (which every SSP transfer holds while it queues bytes for lhd) bumps `shub_gen` and disables SSP. It cancels the MCU-ready and SSP-reset works and clears the pending list. Only after that are the BBD rings and the relay ring cleared. `callback_bbd_on_mcu_ready(true)` records the generation. The work checks it under `comm_mutex` before `ssp_enable(true)` and before each init retry. A transfer timeout's reset work keeps the generation it timed out in (`reset_gen`) and is dropped in a later session, so it can never reset (LHD-kill) the replacement's hub |
| 4 MEDIUM | The final close cleared `s2_cur` and the watchdog without the BBD cleanup, so an armed LHD-killer timer could kill the replacement lhd | `crownlte_shub_s2_close_end()` runs the same `s2_session_cleanup_locked()` as a retirement (transport quiesce, SSP generation stop, rings, LHD killer, relay ring, download window) under the session mutex, before any new session can be authorised. The LHD-killer timer is always stopped (`del_timer_sync()`, not only when the flag says armed). `bbd_enable_lk()` no longer re-initialises a work and timer that may be queued or armed; they are set up once in `bbd_init_lk()`. Sysfs side (430b72cdc): a `/sys/bbd/bbd` store runs `bbd_control()` (`BBD:PassThru=1` arms the LHD killer), so a store racing lhd's last close could re-arm it after the cleanup. Each `/sys/bbd` store now holds the current session like an open file (`crownlte_shub_s2_io_hold()`), so a final close cannot end the session under it; if the store is the last holder, the session ends after it, with the full cleanup |
| 5 LOW | `/dev/bbd_patch` had no poll | `bbd_patch_poll()`: POLLERR for a stale descriptor, else POLLIN \| POLLRDNORM |

### Sol R6

Sol R6 on f81364ac3 found no further issue in the R5 worker/RX pause, the RCU liveness, the
MCU-ready enable serialisation, the timer/final-close cleanup or the sysfs holds, and returned:

| # | Finding | Fix (b9b4c7a85) |
|---|---|---|
| 1 MEDIUM | A running reset work survived retirement: it could pass the generation and reset-condition checks, pause, then resume after the cleanup and the replacement's authorisation (`cancel_delayed_work()` does not drain running work), so `reset_mcu()` could disable SSP and kill the replacement lhd | `reset_mcu_gen(data, gen)` (`ssp_debug.c`): the generation check and every side effect (SSP off, pending list, `bbd_mcu_reset()` = LHD kill or RESET_REQ, counter reset) run under `comm_mutex`, the lock under which `ssp_bbd_session_retired()` bumps the generation. A reset either completes before the cleanup starts (it hits the old lhd), or sees the new generation and does nothing. The reset work passes the generation of the transfer that timed out; `bbd_do_transfer()` now records it and queues the work before releasing `comm_mutex`. The debug work (the other in-S2 reset trigger, same window) passes the generation it read at its start. The bump also marks the hub resetting (cleared by the next session's MCU-ready work after init) and clears `uTimeOutCnt`, `uComFailCnt` and `mcuAbnormal`, so neither work acts on the new lhd because of the old session's counters. No drain under the session mutex is needed. Lock order: `ssp_enable_mutex` -> `comm_mutex` -> `pending_mutex` / bbd node lock / `bbd.lk.lock`; the reset path never takes the session mutex. The other `reset_mcu()` callers (`enable_irq`, `mcu_reset`) are not created in S2 |
| 2 LOW | `bbd_patch_poll()` registered no waiter, so an EPOLLET client got no retirement notification | `poll_wait()` on the patch node's queue before the session check. `bbd_session_retired()` wakes every node's queue (patch included) after the session was marked retired or ended |

Host model (39cbcb2aa): all interleavings of an old-session transfer that times out, the reset
work, the debug work and a retirement followed by the replacement's authorisation. A reset
side effect after the authorisation is a violation. R6: 964 interleavings, 0 violations, none
stuck. The R5 protocol (285 violations), R6 without the locked gate (267) and R6 without clearing
the counters (106) fail. Queueing the work after the unlock alone would still be safe (0); it is
done inside the lock to keep the generation stored with the work consistent. The model checks the
protocol; the kernel code implementing it is reviewed, not executed.

### Sol R7

Sol R7 on 1a2a62589 accepted the R6 reset gate and the patch poll (RESET_REQ only queues
control-ring bytes, signal delivery does not wait for lhd's cleanup, no lock cycle, the other
`reset_mcu()` entry points are excluded by the attribute allowlist) and returned:

| # | Finding | Fix (b80f55fcd) |
|---|---|---|
| 1 MEDIUM | The MCU-ready work cleared `resetting` (and, giving up, disabled SSP) without a generation check. An old work paused after its fourth init failure could survive retirement and clear the replacement's guard. The new generation's debug work could then reset or kill the replacement, because `check_wait_event()` still saw an old enabled sensor's stale timestamp | `ssp_bbd.c` `bbd_mcu_ready_work_func()`: both completions (success, and the give-up after 4 failures) change SSP and reset state only under `comm_mutex`, and only for their own generation. A stale work returns without changing anything. The success completion and the generation bump both refresh the per-sensor stamps `check_wait_event()` uses (`ssp_bbd_fresh_wait_stamps()`) |
| 2 LOW | `bbd_common_poll()` checked the session before registering its waiter, so a retirement between the two (wake included) was missed | `poll_wait()` first, then the session check (`bbd.c`). The ttyBCM poll (`bcm_gps_spi.c`) had the same order and is fixed too |

Audit of every work, timer and thread in the S2 driver set for "a stale completion changes
new-session state". Fixed in b80f55fcd:
- Works the old hub's messages queued:
  - big-data library read/send tasks (`ssp_sensorhub.c`);
  - the timestamp-sync work (`ssp_dev.c`).

  Their requests carry the generation that asked (`ssp_msg.gen_tagged`/`gen`, `ssp_big.gen`,
  `ts_sync_gen`), and `bbd_do_transfer()` refuses a tagged request of an ended session under
  `comm_mutex`. The timestamp-sync work is also cancelled at the bump.
- Leftovers of the old hub's receive path, reset at the bump:
  - the SSP packet assembler `ssp_pkt`, including its `msg` pointer, which could dangle (R8
    S1 replaced this reset: the request is now aborted and freed, not dropped);
  - `pktErrCnt`;
  - an unconsumed MCU `INIT_DONE` completion (the new MCU-ready work would otherwise not wait
    for its own hub).
- The RPC/TL decoder in `bbd_rpc_lh.c` (framing, escape buffer, sequence/ack state) goes back to
  its boot state at every ttyBCM open and retirement (`bbd_parse_asic_reset()`). R8 S3 split this
  reset: framing only at ttyBCM open, and link state only when the hub really restarts.

Checked, no change needed:

| Work, timer or thread | Why it cannot carry stale state into the next session |
|---|---|
| ttyBCM rx/tx worker, which also runs the hub packet parser (`bbd_parse_asic_data` -> `callback_bbd_on_packet` -> `parse_dataframe`) | drained (`cancel_work_sync`) by retirement and by the ttyBCM release before the bump, so parse effects cannot straddle a session change |
| LHD-killer timer and work | always stopped synchronously (R5 #4) |
| reset work and debug timer/work | generation gate (R6 #1) |
| MCU-ready work | R7 #1 |
| sensorhub library thread | delivers already-received library events to userspace only; no hub traffic, no SSP/reset state |
| session watchdog `s2_watch` | part of the session core |
| 150 s report work | read-only |
| HOST_REQ IRQ handler | queues the worker only while the session's transport is busy |
| unreachable or not built: `bbd_on_packet_work` (the `on_packet` callback takes precedence), `bbd_send_packet_work` (`SSP_BBD_USE_SEND_WORK` unset), motor work (`CONFIG_SSP_MOTOR_CALLBACK` unset), HIFI batch work/IRQ, 1 Hz stat timer, S1 selftest (not linked) | — |

Host model (278f31e90) covers all interleavings of these processes:
- the old MCU-ready work: enable gate, init success or 4-failure give-up, completion;
- a retirement followed by the replacement's authorisation;
- the new MCU-ready work (same work item, so it runs only after the old one returned);
- two debug-work runs with the R6 gate.

A violation is an old completion changing state after the bump, or a reset of the replacement
driven by an old stamp.

| Variant | Interleavings | Violations |
|---|---|---|
| R7 | 8424 | 0 (none stuck) |
| R6 behaviour | 8424 | 4592 |
| R7 without the completion gate | 8424 | 1036 |
| R7 without fresh stamps at the bump | 8424 | 451 |

The model has no time, so it does not need the refresh on success; the code keeps it, because
stamps also age during a long download.

### Sol R17 (r17 passed on hardware) and R18: no lock held across a wait for its own taker

Sol R17 on 65f2f39ee resolved R16-S1, S3 and S4; read and poll do not hold the gate across
waits. One item remained.

R17-S1: `enable_irq=0` held `ssp_enable_mutex` (inside the shared gate) while
`disable_debug_timer()` waited in `cancel_work_sync()` for the debug work. The debug work takes
`ssp_enable_mutex` for its hub reset. That deadlock comes from 4.9, but since R17 shutdown and
removal also wait on the gate behind it, so a reboot could hang.

Fix (8bcc6bb1a, `ssp_sysfs.c`):
- The store serialises itself with its own `ssp_enable_irq_lock`. Order: `s2_gate` ->
  `ssp_enable_irq_lock` -> `ssp_enable_mutex`; no work takes it.
- `enable_irq=0` drains the timer and the work with `ssp_enable_mutex` not held, then takes it
  for `ssp_enable(0)`.
- `enable_irq=1` keeps the reset and the timer arm under `ssp_enable_mutex`; it waits for nothing.
- A debug work that runs between the drain and `ssp_enable(0)` can do no more than it could
  already do just before the store.
- `disable_debug_timer()` / `shutdown_debug_timer()` now say: never call with
  `ssp_enable_mutex`, `comm_mutex` or `reset_mutex` held.

Model: `enable_irq=0` and `=1` racing a running debug work, then the removal closing the gate.
R18: 0 of 2041 interleavings deadlock. 65f2f39ee: 151 of 888 deadlock.

Audit of every synchronous wait in `drivers/sensorhub/brcm` (line numbers at 8bcc6bb1a). A
wait deadlocks only if its caller holds a lock that the awaited work, timer or IRQ takes, directly
or through a chain. What the awaited items take:
- debug work and SSP reset work: `ssp_enable_mutex` -> `comm_mutex` -> `reset_mutex`;
- MCU-ready work: `comm_mutex`, `s2_cal_lock`;
- packet, timestamp-sync and big-data works: `comm_mutex`, `pending_mutex`, `ssp_pkt_lock`,
  `batch_events_lock`;
- LHD-killer work and retry work: `reset_mutex` (-> node lock, `bbd.lk.lock`);
- ttyBCM rx/tx works: `xfer_lock`, `wlock`, `rlock`, `ssp_pkt_lock`, `pending_mutex`, node lock,
  and `reset_mutex` only after dropping `xfer_lock`;
- `s2_watch`: `s2_session_mutex` -> everything; `s2_report_work`: nothing of ours;
- the timer callbacks and the HOST_REQ handler: nothing, or `irq_lock` only.

None of these takes the gate, `misc_mtx` or a device lock.

| Site | Caller holds | Waits for | Verdict |
|---|---|---|---|
| `ssp_sysfs.c:321` `enable_irq=0` `disable_debug_timer()` | gate (shared), `ssp_enable_irq_lock` | debug timer, debug work | **fixed** (was under `ssp_enable_mutex`) |
| `ssp_dev.c:854` `ssp_bbd_suspend()` `disable_debug_timer()` | PM notifier chain (read) | debug timer, debug work | ok: nothing of ours; no `ssp_enable_mutex`/`comm_mutex` holder waits on the chain |
| `ssp_debug.c:527-528` `disable_debug_timer()` | (callers above) | — | ok, see callers |
| `ssp_debug.c:538-539` `shutdown_debug_timer()` via `ssp_bbd.c:669` | gate (exclusive) + spi device lock | debug timer, debug work | ok: `ssp_enable_mutex` holders (the `=1` store: drained; debug/reset works) never wait on the gate |
| `ssp_bbd.c:670-673` MCU-ready, packet, reset, timestamp-sync works | gate (exclusive) + device lock | those works | ok: none takes the gate or the device lock |
| `ssp_bbd.c:675`, `:678` flush `debug_wq`, `batch_wq` | same | big-data and batch tasks | ok, same |
| `bbd.c:1880` `unregister_pm_notifier()` | same | a running `bbd_suspend`/`resume` (-> `disable_debug_timer()`) | ok: chain above, no gate |
| `bbd.c:1884-1889` LHD-killer timer and work, retry work, workqueue | same | `reset_mutex` takers | ok: no `reset_mutex` holder waits on the gate |
| `bbd.c:341`, `:356` `bbd_enable_lk()` / `bbd_disable_lk()` `del_timer_sync()` | gate (shared) in `bbd_control()` | LHD-killer timer callback | ok: the callback takes no lock |
| `bbd.c:637`, `:639` `bbd_session_retired()` | `s2_session_mutex`, `s2_power_lock` (+ gate when reached from a syscall) | timer callback, LHD-killer work (`reset_mutex`) | ok: nothing under `reset_mutex` takes the session or power lock (R15 rule) |
| `bcm_gps_spi.c:262-264` ttyBCM open | `misc_mtx`, gate (shared) | IRQ handler, rx/tx works | ok: they take neither |
| `bcm_gps_spi.c:400-402` `bcm_spi_session_retired()` | `s2_session_mutex`, `s2_power_lock` | IRQ, rx/tx works | ok: the workers take neither; their `reset_mutex` holders never wait on these |
| `bcm_gps_spi.c:486-488` ttyBCM release | gate (hold), `s2_session_mutex` (`close_begin`) | IRQ, rx/tx works | ok, same |
| `bcm_gps_spi.c:1457` `bcm_spi_suspend()` flush `serial_wq` | spi device lock | rx/tx works | ok: they take no device lock |
| `bcm_gps_spi.c:1518-1525` shutdown | gate (exclusive) + device lock | IRQ, `tx_work`, `serial_wq` drain | ok: the workers take neither |
| `bcm_gps_spi.c:1752-1757`, `:1771` removal | gate (exclusive) + device lock | IRQ, `serial_wq` drain, `free_irq()` | ok, same |
| `crownlte_shub_s2.c:1239`, `:1241` `s2_watch`, `s2_report_work` | gate (exclusive) + device lock | `s2_watch` (session lock and below) | ok: called outside `s2_session_mutex`; neither takes the gate |
| `bcm_gps_spi.c:1699`, `:1705`; `bbd.c:1923`; `ssp_dev.c:785-796` | probe failure paths | nothing queued (no open or node was admitted) | ok |
| `bbd.c:201-202`, `:266-267` 1 Hz stat | — | — | not built (`DEBUG_1HZ_STAT` is commented out) |

No other `flush_work`, `drain_workqueue` or `kthread_stop` calls are built (`ssp_sensorhub.c`
has only a commented-out `kthread_stop()` and a log string).

### Sol R16 (r16 passed on hardware) and R17: the teardown gate

Sol R16 on 9869289c8 left R15-S1 open, because the removal set flags but did not drain the
syscalls already past them:
- S1: a ttyBCM write could pass its `suspending` check, then call `queue_work()` after the
  removal had destroyed `serial_wq`. The read-side RX restart has the same race.
- S2: the retained SSP `enable_irq` store could call `enable_debug_timer()` after teardown, and
  neither it nor the timer callback checked `torn_down`, so timer and work re-armed forever.
- S3: `bbd_probed` stayed set after a failed first `bbd_init()`, so every later probe got
  `-EBUSY`.
- S4: a `BBD:SSI_PATCH_BEGIN` past the unlocked `dead` check could take `patch_wake_lock` after
  teardown; later commands are refused, so the wakelock blocked suspend for good.

Fix (312a88a43): one mechanism for S1, S2 and S4. `s2_gate` (`crownlte_shub_s2.c`) is an
`rw_semaphore`, taken shared at the outermost level of every externally entered producer:

| Entry point | File | Gate use |
|---|---|---|
| `/dev/ttyBCM` open, read, write, poll | `bcm_gps_spi.c` (`bcm_spi_open()` and so on, wrapping `bcm_spi_do_*()`) | enter: refused once dead (`-ENODEV`, poll `POLLERR`); open also needs `priv->ready` |
| `/dev/ttyBCM` release | same | hold: always admitted (a retired session's release touches nothing), still drained |
| `/dev/bbd_sensor`, `bbd_control`, `bbd_patch` open, read, poll, control write | `bbd.c` (`bbd_gated_*()`) | enter + `bbd_ready` |
| the same nodes' release | same | hold |
| `/sys/bbd/bbd`, `lk_timeout`, `lk_enable` stores | `bbd.c` | enter + `bbd_ready` |
| SSP `enable_irq` store (hub reset + debug timer) | `ssp_sysfs.c` | enter |
| `mcu_power` store (hub power) | `crownlte_shub_s2.c` | enter |
| HOST_REQ IRQ hand-off to `serial_wq` | `bcm_irq_handler()` | no gate: `queue_work()` under `irq_lock` only if `!priv->dead`; the teardown sets `dead` under `irq_lock`, then syncs the IRQ |

Every other SSP store only reaches `ssp_send_command()`, which is refused once SSP is torn down
and arms nothing. The re-arming paths (debug timer, LHD-killer timer, the ttyBCM worker's
self-requeue, the session watchdog) check `torn_down` / `dead` / `busy` / `s2_cur` themselves.

Removal (`bcm_spi_remove()`), in this order:
1. `misc_deregister()`. `misc_open()` calls the ttyBCM open under `misc_mtx`, and that open takes
   the gate, so `misc_mtx` comes first and is never taken under the gate.
2. `crownlte_shub_gate_close()`: `down_write`, then `dead`. This waits for every admitted
   producer to return; every later entry is refused. The gate stays held to the end.
3. `crownlte_shub_s2_teardown()` (session retired; watchdog and report work cancelled).
4. `priv->dead` and `busy = false` under `irq_lock`, IRQ off, `synchronize_irq()`, `serial_wq`
   flushed and destroyed.
5. `bbd_teardown()`:
   - LHD-killer timer `timer_shutdown_sync()` (a later `mod_timer()` is a no-op);
   - works cancelled, workqueue destroyed;
   - `ssp_bbd_teardown()`: debug timer `timer_shutdown_sync()` via `shutdown_debug_timer()`;
     `torn_down` written with `WRITE_ONCE()`;
   - then `patch_wake_lock` and `bbd_wake_lock` released.
6. `free_irq()`, then `crownlte_shub_gate_close_done()`.

The shutdown (`bcm_spi_shutdown()`) also destroys `serial_wq` while lhd may still run, so it does
the same: gate close, `dead` under `irq_lock`, IRQ synced, then the workqueue. This runs at
every trial's final restart, so lhd may log `-ENODEV` for its last hub I/O there (harmless).
`enable_debug_timer()` and `debug_timer_func()` return once `torn_down` is set, and
`reset_mcu_gen()` refuses after teardown.

Wakelocks: `patch_wake_lock` (and `bbd_wake_lock`) are released by the teardown. `bcm_wake_lock`
is never taken. The SSP wakelocks are taken and released in the same function or work
(`ssp_comm_wake_lock` around a transfer, `ssp_batch_wake_lock` in the batch work, which is
flushed) or have timeouts (`ssp_wake_lock`, the sensorhub one). Also new: a session that ends
during a patch download releases `patch_wake_lock`, because its ESW:READY never comes
(`bbd_session_retired()`).

Lock placement: `misc_mtx` (ttyBCM open) / a sysfs active reference -> **`s2_gate`** ->
`s2_session_mutex`, `s2_power_lock`, `ssp_enable_mutex`, `comm_mutex`, `reset_mutex`,
`xfer_lock` and every other hub lock.
- The gate is taken only at the outermost level of a syscall or store, never nested, and never
  while any hub lock is held.
- The teardown takes it holding nothing of ours (`misc_mtx` already released). It removes no
  sysfs node, so it never drains a store that waits for the gate.
- Nothing it waits for under the gate takes the gate: works, timers, the PM notifier chain.
- No gated path blocks on another gated path or on userspace. The longest wait is an SSP
  transfer timeout or a session cleanup (bounded).
- Normal operation adds one uncontended `down_read` per syscall, with no sleep in the IRQ path.

S3: every `bbd_init()` failure happens before the PM notifier and SSP exist, and the LHD killer
cannot be armed then (control is refused until `bbd_ready`).
- BBD entry points are refused until `bbd_init()` completed (`bbd_ready`, set last with release
  semantics). ttyBCM opens are refused until the whole probe completed (`priv->ready`).
- The char devices are now `cdev_alloc()`ed, not embedded in `bbd`. A `chrdev_open()` still in
  flight after a failure therefore holds its own cdev, never memory a retry memsets; the file
  operations find their state by minor.
- A failure unwinds everything (`bbd_init_unwind()`): the LHD-killer workqueue, both wakeup
  sources, the decoded blob, and `bbd_probed` cleared. `bcm_spi_probe()` deregisters ttyBCM
  (waiting for an open in progress, which was refused) and returns the error, so a later probe
  can succeed.
- A success or a removal stays terminal (`second probe refused`).
- A failed `create_singlethread_workqueue()` for the LHD killer is now an init failure, not a
  NULL queue.

Host model (`shub-tlf-test.sh`, every interleaving of atomic steps; R17 vs 9869289c8):

| Scenario | R17 | 9869289c8 |
|---|---|---|
| ttyBCM write + read restart vs remove: `queue_work()` on a destroyed `serial_wq` | 0 of 24 | 1260 of 4200 |
| 2x `SSI_PATCH_BEGIN` vs remove: `patch_wake_lock` held at the end | 0 of 24 | 2260 of 4200 |
| `enable_irq` store + debug timer vs remove: timer armed or work queued at the end | 0 of 93 | 1313 of 2153 |
| failed first `bbd_init()` then retry, opener racing: `-EBUSY`, memset under an open file, wakeup-source leak or no hub | 0 of 115 | 37 of 37 |

Any terminal state with the removal unfinished counts as a deadlock; there are none. Both parts
are needed for the wakelock: without the gate, a command past the check takes it after the
release; without the release, a command admitted before the close leaves it held.

### Sol R15 (r15 passed on hardware) and R16: terminal teardown

Sol R15 on d931eae6a resolved R14-S1 to S4, R13-S1 and R13-S2, and found no reverse lock edge.
One item remained, R15-S1. The never-cancelled retry work stayed timer-queued across a driver
removal. `bcm_spi_remove()` left every BBD/SSP timer and work running, and a re-probe then
memset `bbd` over them. This is reachable by unbinding the parent SPI controller.

Fix (404b59450): removal is terminal, and drains everything in three steps.
1. `crownlte_shub_s2_teardown()` (`crownlte_shub_s2.c`): no new hub session (`s2_dead`). The
   current session is retired while the transport still exists (full cleanup); its files become
   stale, so their I/O, poll and release touch nothing. The session watchdog and the 150 s report
   work are cancelled synchronously.
2. `bcm_spi_remove()`: `/dev/ttyBCM` is deregistered (it was not before). The HOST_REQ IRQ is
   switched off and synced, and `serial_wq` is flushed and destroyed.
3. `bbd_teardown()` (`bbd.c`):
   - `dead` is set under `reset_mutex` before any drain, so no control command, reset, retry
     scheduling or LHD-killer queueing happens afterwards;
   - the PM notifier is unregistered (it re-armed the SSP debug timer);
   - the LHD-killer timer and work and the retry work are cancelled synchronously (the retry
     outside `reset_mutex`), and the BBD workqueue is destroyed;
   - `ssp_bbd_teardown()` then stops SSP (see the table).

A failed `bbd_init()` runs the same `bbd_teardown()` (R17: no longer; it now unwinds and stays
retryable, see above). `bbd_init()` refuses a second probe (`bbd_probed`), so it never memsets
state whose works may be live; the hub stays down until reboot. `priv` is kept, not freed, because a stale ttyBCM file may still poll its wait queue: a
one-time leak on a terminal removal. Normal epoch drops stay cancellation-free.

Works and timers handled on removal:

| Owner | Item | Handling |
|---|---|---|
| BBD | LHD-killer timer and work | sync cancel |
| BBD | retry work | sync cancel, outside `reset_mutex` |
| BBD | its workqueue | destroyed |
| BBD | PM notifier | unregistered |
| SSP | SSP state | off, and `torn_down` set under `comm_mutex` (no MCU-ready work can enable it again) |
| SSP | debug timer and work; MCU-ready, packet, reset and timestamp-sync works | sync cancel |
| SSP | big-data tasks on `debug_wq` | flushed |
| S2 glue | session watchdog; 150 s report work | sync cancel |
| ttyBCM | its workqueue | flushed and destroyed |
| ttyBCM | its IRQ | off, synced, freed |
| — | not built: the 1 Hz stat timer (stopped if built), motor, HIFI batch and send-packet works | — |
| — | the sensorhub library thread | left: it only waits for events |

Host model: with `dead` set before the synchronous cancel, nothing is left scheduled in any
interleaving; cancelling first and then setting `dead` leaves work scheduled.

### Sol R14 (r14 passed on hardware) and R15

r14 passed on hardware (see the status at the top). Sol R14 on 9ff63b014 resolved R13-S3 and
raised four rare-path items, all fixed in 1996bf942:

| # | Problem | Fix |
|---|---|---|
| S1 | A drop advanced the epoch, unlocked, then cancelled the retry work non-synchronously. A new refused reset could set pending and schedule in between, and the cancel removed that work: the reset never ran | `bbd.c`: one sleepable `bbd.lk.reset_mutex` covers three things: every epoch bump / pending drop (session cleanup, hub restart, ESW:READY, PassThru=0); setting pending plus scheduling; and the whole reset execution. The retry work is never cancelled: a stale run finds no pending reset or a changed epoch, and does nothing |
| S2 | A retry passed its epoch check, recovery and MCU init completed meanwhile, then `on_mcu_reset` set SSP "resetting" before the second check suppressed the kill, so debug recovery skipped forever | Under the mutex the epoch cannot change during an execution. There is one check, before any side effect |
| S3 | The RESET_REQ fallback (LHD killer off) had no second check | The same mutex section covers RESET_REQ |
| S4 | The sysfs pin moved at the first node-open attempt, so a failing open (e.g. the ttyBCM kzalloc) ended the session in its error-path close | `crownlte_shub_s2_open_done()` moves the pin only at the end of a successful `bbd_common_open()` / `bcm_spi_open()` |

Lock order:
- **Placement:** `s2_session_mutex` -> `s2_power_lock` -> `reset_mutex` (session cleanup, hub
  restart); `comm_mutex` (`reset_mcu_gen()`) -> `reset_mutex`.
- **Inside it:** `reset_mutex` -> bbd node lock (RESET_REQ), `bbd.lk.lock`.
- **Never under it:** nothing holding `reset_mutex` takes the session, power, xfer, ssp_pkt, pending
  or comm locks.
- **xfer_lock:** the ttyBCM worker releases `xfer_lock` before it resets.
- **Context:** all takers run in process context (works and lhd syscalls).

Host model: a deferred reset against a drop, a recovery and a new request, all interleavings, with
the LHD killer on and off.

| Code | LHD killer | Interleavings | Lost | Stuck | Stale RESET_REQ |
|---|---|---|---|---|---|
| R15 | on / off | 90 | 0 | 0 | 0 |
| 9ff63b014 | on | 12994 | 698 | 4253 | 0 |
| 9ff63b014 | off | 12994 | 698 | 0 | 4253 |

### r13 hardware result and R14

The owner ran r13 (66d260245) on hardware on 2026-11-14 as a diagnostic, and it **passed**:
- **lhd:** ran once with no restarts; ESW:READY.
- **Hub identity:** MCU ID 85, firmware revision 19121600; `mcu_rev` BR0119121600 (twice).
- **Power:** `mcu_power` 1, GPS_PWR_EN 1.
- **IIO:** all 26 devices ok.
- **150 s report:** resets 0, timeouts 0, comm fail 0.
- **`dumpsys sensorservice`:** all 25 hub sensors listed, with live accel (~9.76 m/s^2) and lux
  events.
- **Kernel:** no WARN, BUG or lockdep splat.

R14 (76360674d) fixes Sol R13 and two observations from that log:

| # | Problem | Fix |
|---|---|---|
| Sol R13-S1 | A reset refused by the rate limit was never retried. After 3 patch-timeout resets in 5 min, the 4th LHD-killer reset was refused and the hub stayed stuck: SSP stays "resetting" during the download, so its debug worker cannot recover it | `bbd.c`: a refused reset stays pending and is coalesced, and a delayed work retries it when the backoff ends. The pending reset carries a reset epoch; the epoch changes when the hub restarts (LDO37 on, patch download start), recovers (BBD:PassThru=0, ESW:READY) or the session changes. A stale pending reset is then dropped. (R15 replaced R14's locking here: see "Sol R14") |
| Sol R13-S2 | A session started by a `/sys/bbd` store was ended by the store's own release. Hardware showed this: `lk_enable` started session 1 and ended it at once, and session 2 started at the `bbd_control` open | `crownlte_shub_s2.c`: such a session holds one extra file count (`sysfs_pin`) until the same execution opens its first hub node. So a normal lhd start has exactly one session. The 1 s watchdog, armed at session start, still retires it if lhd dies or execs first |
| Sol R13-S3 | The window close read its two sets of counters in two lock holds | One snapshot in one hold, printed outside it |
| r13 log (b) | The patch goes as rpc id 5 (455 frames, 416013 data bytes), but the log said "0 followed the pinned blob" | The pinned blob is exactly 455 records of `[0xF1][len16 LE][data]` (453 x 916, 139 and 16 data bytes), one per rpc-5 frame, and 416468 - 455 = 416013. `bbd_blob_follow_rec()` (`bbd_rpc_lh.c`) also learns a blob-side skip per frame, and the per-id window measure uses it. Measure only: the 4.9-format compare and the enforce option are unchanged. **Hardware (r14):** header 6, blob skip 7 per frame; all 455 frames followed the pinned blob to its end, in order. So each frame is 6 bytes of lhd's own followed by the record from its 8th byte on. I had predicted header 0 / skip 1 (the record minus its 0xF1 byte); the r14 run showed that was wrong in detail, and the learned values are correct. r14 also logged `rpc id 0: 1 frames, 0 data bytes` in the window |
| r13 log (a) | `set_light_coef - MSG2SSP_AP_SET_LIGHT_COEF CMD fail -1` before ESW:READY | Identical on 4.9: the HAL's `hh_check_coef` write comes before the hub is up (LOG49:583-592), and MCU init sets the coefficients after ready with the same values (LOG49:1602, r13). Nothing is lost; unchanged |

Reset limiter callers audited for "refused once, never retried". All of them now get the deferred
retry:
- the LHD-killer patch timeout (`bbd_lk_work`);
- the ttyBCM worker's no-response reset (`bcm_rxtx_work_func`);
- the SSP transfer-timeout reset work and the debug work, both through `reset_mcu_gen()`.

ESW:CRASHED only sets flags, since lhd restarts the hub itself. The `reset_mcu()` callers in
sysfs (`enable_irq`) and the factory code (`mcu_reset`) are not created in S2.

Host tests:
- **Deferred reset:** reset requests every 10 s for 1 h, then silence. Every refused reset is
  executed within the backoff (longest wait 300 s), and nothing is left pending.
- **Patch measure:** a synthetic version of the record format (frames of record minus the 0xF1
  byte) is followed to the blob end, while the old compare matches 0 of 3. The real frames are
  learned as header 6 / skip 7 (r14 hardware).

### r12 hardware trial and R13 (vendor lhd compatibility)

The owner ran `shub-s2-r12` on hardware on 2026-11-14, and it failed: the sensors never came up.
Every lhd start ran the same way:
1. Its first write, to `/sys/bbd/lk_enable`, was refused, because lhd had not yet opened a hub
   node.
2. The session started, and the patch download ran: 445 TX frames < 1 KB, as ordinary RPC frames,
   which the internal-packet window measure counted as 0.
3. lhd then sent RPC ids 46 and 43 (a newer codec than 4.9's enum), and both were refused.
4. lhd's `O_RDWR` open of `/dev/bbd_sensor` was refused, and lhd asserted and exited.

After the 4th power-on, the per-boot LDO37 limit stopped the hub for the rest of the boot. The S2
hardening was stricter than what the vendor lhd does. Fixes (66d260245), under the owner's "same as
4.9" boundary and the daily-driver rule:

| # | Problem | Fix |
|---|---|---|
| F1 | `/sys/bbd` stores before any hub node is open were refused | `crownlte_shub_s2_io_hold()`: a caller that is not the current session's execution goes through the full first-open checks (`crownlte_shub_s2_trusted_open()`), and starts or joins its session. Other live executions and earlier ones stay refused |
| F2 | lhd->chip content rules refused the vendor lhd's traffic | Every content rule now runs in audit mode by default: forwarded, counted, and each new rpc id logged once. That covers the rpc id set, the relay match, the rpc list structure, and the internal-packet window and budget. Framing integrity and the buffer/ring bounds stay enforced. DT `samsung,shub-tx-enforce` restores enforcement. The opt-in patch content enforcement is unchanged. The download window now measures every RPC id it carries (frames, bytes, blob follow), so its close line names the RPC that carried the patch |
| F3 | `/dev/bbd_sensor` read-write open was refused | 4.9 had no open-mode check and no write op on this node (`bbd_fops[1].write = NULL`); sensor responses come through the kernel RX decoder. The open-mode check is gone. `bbd_sensor` and `bbd_patch` still have no write op, so a write fails with -EINVAL, as on 4.9 |
| F4 | Per-boot caps ended a function for the rest of the boot | Replaced by rate limits with exponential backoff (`include/soc/samsung/crownlte_backoff.h`), never permanent. LDO37 "on" requests: 4 per 60 s, then 30 s doubling up to 5 min (`acpm_mfd.c`; same register, mask and values). Kernel hub resets, including LHD-killer kills: 3 per 5 min, then 1 min doubling up to 5 min (`bbd.c`). A quiet window lowers the backoff level again |
| F5 | A ttyBCM write in which an item was refused returned -EPERM for the whole call, although the accepted frames were already queued | As on 4.9, the write returns the bytes consumed; enforce mode keeps -EPERM |

F5 also covered the rest of lhd's start-up and the GNSS path, against the 4.9 driver, LOG49 and
the r12 logs:
- ttyBCM fops: identical to 4.9 (no ioctl, same read, poll, and nonblocking behaviour).
- `/sys/bbd` attributes `bbd`, `pl`, `lk_timeout` and `lk_enable`: same modes as 4.9; all covered
  by F1.
- `bbd_control` strings lhd sent: PassThru, ESW:READY, NOTREADY and CRASHED, and LHD:STOP. All are
  handled. Only the kernel debug switches are refused, and they still return success.
- The `bbd_sensor` and `bbd_patch` open sequence: matches LOG49.
- GPS_PWR_EN: written only by lhd through the claimant; the 1 is refused only while LDO37 is off,
  which is the right order.
- gpsd and the GNSS HAL: only wakelocks and IPC to lhd. No kernel node errors and no SELinux
  denials in the r12 logs.
- Touch rails (LDO35/LDO43): they keep a per-boot "on" limit, but they switch only at probe. So
  that limit does not end touch in use, and it is outside the sensor hub; left as is.
- The `/dev/ssp_sensorhub` instruction allowlist (HAL to hub, the owner's no-injection mitigation)
  is unchanged. It is the next thing to watch once lhd runs; it logs each refused instruction.

### Sol R11

Sol R11 on 641dcbaba resolved R10-S1 and confirmed the sequential R10-S2 cases. It raised one
race, S1. The owed flag was cleared under `s2_power_lock`, but the link reset ran later, after an
unlocked sleep. A delayed caller could therefore reset after another caller's off/on and reset,
or after a session change. That stale reset wiped the new framing and aborted a new answer.

Fix (c22818523): `s2_power_lock` becomes the hub power-op mutex.
- **Power write:** it now covers the whole operation: pre-read, rail write, verify, the 20 ms
  settle sleep and the RX link reset. The flag is cleared and the reset is done in one section.
- **Other link resets take it too:**
  - session cleanup, i.e. retirement and final close (`s2_session_cleanup_locked()`);
  - the patch-download start (`crownlte_shub_s2_hub_restarted()`, called from `bbd_control()`).

Lock order:
- **Main chain:** `s2_session_mutex` -> `s2_power_lock` -> `xfer_lock` -> `ssp_pkt_lock` -> `pending_mutex`.
- **Session cleanup also takes,** under `s2_power_lock`: `comm_mutex` -> `pending_mutex`, and the bbd node locks.
- **`s2_trust_lock`** is released before a retirement, so it never nests with `s2_power_lock`.

Who takes `s2_power_lock` (process context only, never with an inner lock held):
- the `mcu_power` store (lhd syscall);
- probe;
- `bbd_control()` (lhd's control write or the `/sys/bbd/bbd` store);
- retirement and final close (lhd open/close syscalls, store holds, the `s2_watch` work).

It is never taken in the RX worker. `mcu_power_get()`, which runs under `comm_mutex`, takes no
lock.

Host model: two power-ons, a session change and RX answers, all interleavings. R11 has 0 stale
resets in 210 interleavings; the 641dcbaba design has 840 in 3,780.

### Sol R10

Sol R10 on 9aca881ef resolved R9-S1, S2 and S4. It accepted the X1 abort (safe against a
waiter timeout and against buffer detachment) and X2's contexts and lock order. It raised
two rare-path items, both fixed in 3c2e34979:

| # | Finding | Fix |
|---|---|---|
| S1 | The matched-READ length-mismatch path did not reset the assembler. With a header length of 0 it stayed in the header state with `required == 0` and reprocessed the same header, which could wrongly abort a newly queued request with the same options | `ssp_bbd.c`: both the mismatch path and the unmatched path first reset to "4 fresh header bytes", and only then set up discard mode for a non-empty payload |
| S2 | PMIC error paths could skip a needed RX link reset. (a) An enable whose verify read failed recorded no transition, so a retry saw "already on". (b) A failed off-verify left a cached "on" that a later failed read trusted | A sticky "link reset owed" flag (`crownlte_shub_s2.c`). The pure helper `shub_power_link_step()` lives in `crownlte_shub_session.h`; the flag is held under `s2_power_lock` and is true at boot. Rules below |

S2 flag rules:
- **Set** by every off attempt (any outcome), by an on that doesn't start from a verified on, and by a failed preliminary read.
- **Cleared** only by the link reset done after an on that reads back on.
- **Never trusted:** the cached state is not used for this decision.
- **Bias:** when the state is unknown, it errs toward resetting. A missed reset after a real chip restart breaks the sensors, while a spurious one at worst admits one duplicate retransmission.

Host test: every sequence of up to 3 power writes over the attempt/verify matrix, 33,824 in all.
It finds no reset without a read-back on, no missed reset, and no reset on an idempotent verified
on. The R9 rule misses 4,161 resets. Removing the "on not starting from a verified on" rule fails
300 sequences.

### X1, X2 (after Sol R9, before R10)

I left two rare paths open after R9; both are fixed in b1d1ae577 under the daily-driver rule:

| # | Problem | Fix |
|---|---|---|
| X1 | A matched AP2HUB_READ answer was assembled with the request's length, not the length in its own header. An answer of a different length desynchronised the stream | `ssp_bbd.c` compares the header length with the request. The header length is the payload length; 4.9's own `bbd_on_packet_work_func()` reads it that way (`p += chLength`). On any mismatch, shorter or longer, the request fails: it is aborted and its waiter gets an error, with no partial data. Exactly the header-declared payload is skipped, using the R9-S2 discard mode, and parsing continues with the next header. Logs are rate-limited, with a counter |
| X2 | The ESW:READY assembler reset ran outside `xfer_lock`, so it could cut an RX pass in the middle of a packet | `callback_bbd_on_mcu_ready()` now runs it through `bcm_spi_rx_serialized()` (`bcm_gps_spi.c`), in the order `xfer_lock` -> `ssp_pkt_lock` -> `pending_mutex`. It runs only in lhd's control write: `on_mcu_ready(true)` is called only by `bbd_control()` on ESW:READY, whose callers are `bbd_control_write()` and the `/sys/bbd/bbd` store. The RX worker never calls it, so `xfer_lock` is never already held there |

Only the phone can confirm X1's premise: that this firmware fills the header length of READ
answers. If it did not, every hub read would fail with a `hub answer length` line right after
ESW:READY.

### Sol R9

Sol R9 reviewed 7f0991015 against 86aab1de6 and resolved R8 S1, S2 and S4. R8 S3 stays open, and
is covered by S3 and S4 below. All four findings are fixed in 3a23d7e68:

| # | Finding | Fix |
|---|---|---|
| S1 | AP2HUB_WRITE reported success when its payload was dropped: `bbd_send_packet()` returns 0 when the sensor ring is full, and the `< 0` check accepted that | `ssp_bbd.c`: only the full enqueue (payload + 2-byte size) counts. Anything else aborts the request at once: its waiter fails, and a RETURN request is no longer queued for an answer that cannot come |
| S2 | An answer without a request (its request had timed out) broke the stream. The assembler threw away the rest of that chunk, which could include valid packets, and then parsed the answer's payload as headers. `bbd_find_ssp_msg()` had already reset to the header state, so it was misparsing rather than the exact wedge Sol described | An unmatched READ answer is skipped by the length in its header, in a new discard mode that stores nothing and has no size limit. An unmatched WRITE request has no payload and is simply skipped. Parsing then continues with the next header. Logs are rate-limited, with a counter |
| S3 | Every `mcu_power=1` reset the RX link history, including an idempotent write while LDO37 was already on | `crownlte_shub_s2.c` reads the previous LDO37 state back from the PMIC first (the last successful value if the read fails). The link resets only on a real off -> on transition |
| S4 | The decoder reset and the SSP assembler reset were two separate lock sections, so an RX pass between them could be cut | `bcm_spi_hub_restarted()` runs the assembler reset inside its own `xfer_lock` section, in the RX worker's order: `xfer_lock` -> `ssp_pkt_lock` -> `pending_mutex`. No path takes these locks in reverse |

### Sol R8

Sol R8 on 86aab1de6 confirmed the R7 fixes (no new lock-order cycle in the `comm_mutex`
sections). It returned four findings. Under the owner's daily-driver rule, every finding and
every related defect found along the way is fixed (6ab08f5d3).

| # | Finding | Fix |
|---|---|---|
| S1 | Retirement lost a request whose answer was half received: `bbd_find_ssp_msg()` had already taken it off `pending_list`, so no cleanup pass saw it | The packet assembler runs under `ssp_pkt_lock`. Every reset of it goes through `ssp_pkt_drop_locked()` (`ssp_bbd.c`): session change, MCU ready, hub restart, oversize packet. That function aborts the held request: its waiter is woken with a failure, and the request is freed |
| S2 | A failed or refused big-library read still published a zeroed or partial buffer as a full result | `ssp_read_big_library_task()` (`ssp_sensorhub.c`) reads into a private buffer. It publishes the buffer only when the read is complete and its session is still current. `IOCTL_READ_BIG_CONTEXT_DATA` also refuses data of an ended session |
| S3 | Resetting the decoder's reliable state at every ttyBCM open misrouted a running hub's next reliable sensor responses to lhd. lhd has no way back to SSP (`/dev/bbd_sensor` has no write) | `bbd_rpc_lh.c` now has two resets, plus a resync rule. Details below |
| S4 | An allocation failure left the dataframe cursor at the big-data descriptor, so its bytes were parsed as instructions | `ssp_big_desc_take()` (new pure header `ssp_big_desc.h`) consumes the whole descriptor before anything can fail. A truncated descriptor ends the frame through `error_return`. An unknown type, a type without a task (HIFI batch is not built, and 4.9 queued a NULL work function) or no memory skips the descriptor |

S3 resets and resync:
- **Framing reset at every ttyBCM open.** A half-decoded frame is dropped. The link state is kept, because the hub may keep running across a close and reopen.
- **Link reset (sequence/ack and the reliable channel) only when the hub really restarts.** That is LDO37 on, a patch download starting (`BBD:PassThru=1`), or a session retired or ended.
- **Resync.** After a link reset, and at boot, the first reliable packet sets the base.

  On 4.9, the old numbers survived a hub restart. So the new hub's first reliable packets could be misrouted to lhd the same way, until the sequence numbers met again.

Related defects in the same request path, fixed in the same commit:
- **Aborted requests failed silently.** A request woken by `clean_pending_list()` (hub reset, session change) returned an unfilled buffer as a success. `ssp_msg_abort_locked()` now marks it through `abort_hook`, and the transfer fails with -1. It is not counted as a timeout.
- **Timeouts leaked.** A waiter that timed out while its request was still queued took the request off the list and never freed it; this leaked on every timeout with no answer. That waiter now frees the request.
- **Late answers wrote into freed memory.** If the assembler already holds a timed-out request, the caller's buffer is detached first, so a late answer is discarded instead of written into memory the caller has freed.
- **`bbd_find_ssp_msg()` race and leak.** It used to check the request after dropping `pending_mutex`, and leaked on its error exits. It now decides under `pending_mutex` and aborts what it cannot use.
- **AP2HUB_WRITE.** The payload is sent under `pending_mutex`, so the waiter can't free the buffer during the send. A send failure, or a request whose waiter already left, now aborts the request. 4.9 leaked it, or sent a zero-filled buffer.
- **An oversize packet** used to leave the assembler stuck. It is now dropped.
- **Big-library tasks.** Allocation failures are checked. The send task sends only what was staged. S2 stages nothing, so 4.9 would have read from NULL.

Host tests (37f334c84):
- **S1 ownership model.** One request across its waiter (answer or timeout, tail section, caller return), the assembler (never answers, or takes and completes it) and an optional drop, all interleavings:

  | Rules | Interleavings | Leaks | Double frees | Writes after return | False successes |
  |---|---|---|---|---|---|
  | R8 | 137 | 0 | 0 | 0 | 0 |
  | R7 | 137 | 62 | 0 | 14 | 9 |

- **S3, the real decoder** with reliable `IRpcSensorResponse` frames, 12 steps:
  - after a reopen the sequence continues: a retransmission is still not processed twice, and the next packet reaches SSP;
  - a half frame is dropped by a reopen;
  - a sequence gap goes to lhd;
  - after a hub restart the first reliable packet sets the base.

  Mutations: a reopen that also unsyncs fails 1 step; no first-packet base fails 2; the R7 behaviour fails 4, including Sol's case.
- **S4.** The descriptor is consumed whole or not at all. In a dataframe walk, an allocation failure no longer turns descriptor bytes into instructions; the R7 order fails.

### Sol R2 (review of 7bda7115e/1eedd0a62 + ramdisk 4d006cc) and how each finding is fixed

Sol R2 confirmed that R1 #1, #2 and #4 are fixed. The owner policy question it raised (the
BLOCKER on the unclassified RPC ids and internal commands) is open with the owner. No filter was
weakened for it.

| # | Finding | Fix |
|---|---|---|
| 2 HIGH | The setup task is pid 1 of its CLONE_NEWPID namespace, not global pid 1, so the handover, the calibration and the seal were always refused and every hub open failed closed | Kernel (`crownlte_shub_s2.c`): new write-once `<spi20.0>/setup_task`, accepted only from global pid 1 in the initial pid namespace (`s2_caller_is_global_init()`). It takes the setup task's global pid and holds its `struct pid`, so a reused pid number can never match. `trusted_lhd`, `efs_cal/*` and `seal` accept writes only from that exact task (`s2_writer_is_setup()`). Ramdisk: the real init (`init.c` `shub_authorize()`) writes clone()'s return value once, retrying for up to 10 s. The child (`romram.h` `rr_shub_setup_ok()`) waits until `setup_task` reads `1` (it reads `1` only for the authorised task) before any restricted write. A namespace pid 1 is never trusted on its own |
| 3 HIGH | A split opening ESC was not counted as pending, so with 12 bytes free the 13-byte frame spun the copy loop forever while holding `wlock` | `bbd_rpc_lh.c`: `bbd_tl_filter_pending()` counts a retained ESC, so output <= input + pending. `bbd_tl_filter_tx()` takes an output capacity and refuses anything that would exceed it. `bbd_tl_filter_tx_ring()` feeds at most `bbd_tl_filter_room()` bytes (otherwise -ENOSPC with nothing changed) and appends in at most two bounded copies. `bcm_spi_write()` uses it; `poll` reports POLLOUT only when a write can make progress. Host test: the exact case, plus 30,752 exhaustive split x head x fill cases. Reverting only the pending fix makes 9 checks fail |
| 4 HIGH | The executable inode did not establish a trusted, untraced task, and inherited or passed FDs bypassed the open check | `crownlte_shub_s2_trusted_open()` additionally requires: lhd is a direct child of the authorised setup task (which execs Android init); no thread is traced. On success the process is made non-dumpable, so a same-uid tracer now needs CAP_SYS_PTRACE. `crownlte_shub_s2_trusted_io()` re-checks on every read/write of `/dev/ttyBCM` and `/dev/bbd_{sensor,control,patch}`, and on every store to `/sys/bbd/{bbd,lk_timeout,lk_enable}`, that the caller is that thread group and not traced |
| (owner request) | Make patch-content enforcement possible | `bbd.c` `bbd_dlw_account()`: each download data packet is compared with the decoded pinned blob at the next sequential offset, after a fixed header length learned from the first match (0..31 bytes). Default: measure-only. With DT `samsung,shub-patch-enforce` on the hub node, a packet that does not continue the blob is refused. Not set in the r2 DTB. See section 4, "Enabling patch-content enforcement" |

### Sol R1 (review of 14abe88b0) and how each finding is fixed

| # | Finding | Fix |
|---|---|---|
| 1 HIGH | `LHD:STOP` + >= 1024 bytes left `resetInfo` unterminated, so `strlen()` read out of bounds (and `LHD:STOP` alone gave copyLen -1) | `ssp_bbd.c` `callback_bbd_on_control()`: prefix match, copy at most `sizeof - 1` into a zeroed buffer, truncation logged. `makeResetInfoString()` takes source length and destination size and always terminates. `ssp_sysfs.c` `bcm_minidump_show()`/`reset_info_show()` and `ssp_debug.c` use strnlen/memchr/scnprintf only. One mutex covers the writer and the readers |
| 2 HIGH | open enabled HOST_REQ before the protocol init, and the register dump shared tx/rx buffers with the worker without a lock | `bcm_gps_spi.c`: `xfer_lock` held around every SSI transaction (construction, the allowlist check in `bcm_spi_sync()` with `lockdep_assert_held`, the transfer, the response, both halves of an indirect read). `bcm_spi_open()` disables HOST_REQ, cancels the work, takes `xfer_lock`/`wlock`/`rlock` for the ring reset, the protocol setup and the dump, and enables HOST_REQ last. `bcm_spi_release()` disables HOST_REQ and drains the work first. The worker re-checks "open" and re-enables the IRQ only while open, and resume does the same |
| 3 HIGH | any opener of ttyBCM could send any RPC | (a) only the pinned lhd (G9); (b) TX policy on the write path (G10). See section 4 and the residual risks |
| 4 MEDIUM | IRQ and misc device registered before the state they use | `bcm_spi_probe()`: everything is initialised first, HOST_REQ is requested with `IRQF_NO_AUTOEN`, `/dev/ttyBCM` is registered last (before `bbd_init()`), and the error path unwinds in reverse |

The S1 configuration does not build on this branch: the S1 guard mode forbids the char devices
and the patch file that S2 adds. S1 stays on `crownlte-sensors-s1`.

## 2. What runs

Kernel (DT `spi@13ac0000/sensorhub@0`, `ssp,BCM4773`):

1. `bcm_spi_probe()` (`bbdpl/bcm_gps_spi.c`) defers until the gps driver and the sealed ACPM write
   policy exist. It then checks that SW_CONF reads SPI and USI_CON is out of reset (no bus access
   otherwise), takes MCU_REQ (driven 0), MCU_RESP and HOST_REQ, initialises all transport state,
   requests the level IRQ "ttyBCM" with `IRQF_NO_AUTOEN` (enabled only when a trusted open has
   finished its setup), and registers `/dev/ttyBCM` last.
2. `bbd_init()` (`bbdpl/bbd.c`) checks the patch pin (G2) and creates `/dev/bbd_sensor`,
   `/dev/bbd_control`, `/dev/bbd_patch` (dynamic major; userspace uses the names), `/sys/bbd/*` and
   the PM notifier.
3. `ssp_bbd_probe()` (`ssp_dev.c`, called directly instead of through the 4.9 "dummy" spi_device):
   - the S2 glue: claims GPS_PWR_EN, creates `/sys/class/sec/sensorhub/mcu_power` and
     `<spi20.0>/efs_cal/`;
   - the 4.9 `ssp_probe()`: AP_SLEEP (gpa0-5) driven 1; 26 IIO devices with the 4.9 record layout
     under `13ac0000.spi/spi_master/spi20/spi20.0` (the path the vendor ueventd and SELinux
     use); `/dev/batch_io`; `/dev/ssp_sensorhub` and the input device `ssp_context`; the Samsung
     `sensors` class (attribute allowlist); the 5 s debug timer;
   - a passive report scheduled at 150 s uptime.

ROM-RAM PID1 (build-33):
- After the manifest check, PID1 re-hashes `/vendor/bin/hw/lhd` and `/vendor/etc/sensor/lhd.conf`
  against the pins (G6) and stops the ROM stage on any mismatch.
- It makes `/mnt/vendor/efs` a read-only RAM tmpfs holding the build-32 files, the FactoryApp
  files the HAL reads (`version`, `predefine0..15`) and the calibration that 4.9's kernel read
  (`gyro_cal_data`, `baro_delta`).
- It writes `gyro_cal_data` and `baro_delta` once into `<spi20.0>/efs_cal/`, then writes `seal`.
- Right before it creates the Android container, the real init raises
  `kernel.yama.ptrace_scope` to 2: from then on only CAP_SYS_PTRACE holders can attach to any
  process (section 4, ptrace model).
- The ROM stage runs in a CLONE_NEWPID child: pid 1 of its own namespace, not global pid 1. The
  real init (global pid 1, `init.c`) authorises that child's global pid once through
  `<spi20.0>/setup_task`. Only that task may then write the identity, the calibration and the
  seal. The same task later execs Android init, which starts lhd.
- Once sysfs is mounted and the authorisation is visible, it writes the `<major>:<minor> <inode>`
  of the `/vendor/bin/hw/lhd` it hashed to `<spi20.0>/trusted_lhd`. From then on the kernel opens
  the hub nodes only for that executable, started by that task (G9).

Android (vendor, unchanged): `init.gps.rc` starts `lhd` (user gps, group system) and `gpsd`
(class main). The sensors HAL (`android.hardware.sensors@1.0-service`, `hals.conf` ->
`sensors.sensorhub.so`) opens the IIO devices.

GNSS: `gpsd` talks only to lhd (pipes and sockets), and lhd sends its GNSS RPCs over the same
stream frames. GNSS therefore needs no kernel code and causes no kernel-originated write
beyond what is listed in section 3. It is not disarmed, and it is **not tested in S2**: the
GNSS core powers up only on a location request (`bbd_control : GPSD:CORE_ON`).

## 3. Every hardware write and its gate

Anything not listed is a read. "As S1" means unchanged from `sensors-s1.md` section 3.

| When | Write | Gate / why it is safe |
|---|---|---|
| boot | CHUB sysreg SW_CONF = SPI, USI_CON reset clear, SPI controller init, the S1 pin groups, CS gph0-3 high, MCU_REQ gph0-5 = 0, GPS_PWR_EN gpg0-2 = 0 | as S1 |
| boot | gpa0-5 (AP_SLEEP) pin group: function output, pdn output0 (4.9 `ssp-batch-wake-irq`, DTS49 423-431); then driven 1 | as 4.9 `ssp_parse_dt()`. gpa0-5 has no other user in the int7 DT |
| boot | HOST_REQ gpa1-7: `request_irq(level high, IRQF_NO_AUTOEN)` programs the alive EINT for that pin; it stays disabled until lhd's `/dev/ttyBCM` open finishes its setup | as 4.9 `bcm_spi_probe()`. First IRQ use of this pin on 6.12 (S1 only read the level) |
| lhd: `mcu_power` 0/1 | S2MPS18 L37CTRL 0x6e bits 7:6 (0x2c <-> 0xec) | only `crownlte_shub_s2_mcu_power_set()` -> the ACPM exact-rail policy proven in S1: DT `samsung,acpm-shub-power` + sealed `shub_rail`; type 1 / reg 0x6e / mask 0xc0 / value 0xc0 or 0x00 only; vsel must read 0x2c; read-back; "on" requests rate-limited (4 per 60 s, then a backoff of 30 s doubling to 5 min; R13 F4, never a per-boot end). "0" first drops GPS_PWR_EN, then the rail |
| lhd: `GPS_PWR_EN/value` 0/1 | gpg0-2 | the S2 driver holds the claim. A user write is refused without a claimant, and a 1 is refused while LDO37 is off. Every write is logged |
| every transfer | MCU_REQ pulses (hello/bye) | 4.9 `bcm477x_hello()` |
| every `/dev/ttyBCM` open | 32 SSI debug frames: indirect AHB **reads** of 16 HSI words | as S1 (4.9 `bcm_spi_open()` dump) |
| lhd traffic | SSI **stream** frames (control byte 0x58/0x70, set by the kernel): lhd's RPCs, including the ESW RAM patch to chip RAM 0x00800161 | only the pinned lhd can write (G9), and only frames the TX policy accepts (G10); G2/G5/G6 below. The patch is volatile and byte-identical to 4.9's (owner-approved 2026-11-14) |
| PZC error with FC retries | SSI debug write-1-to-clear of HSI_ERROR_STATUS (0x2c, value 0x17) | the only kernel debug-mode write (G4), as 4.9 `bcm_ssi_chk_pzc()` |
| hub init and HAL use | SSP messages through lhd: sensor positions, glass type, mag matrix and cal, thermistor table, time, gyro/accel cal, prox thresholds, light coefficients, enable/delay/batch, context-library instructions | 4.9 normal-operation commands only. Factory, self-test, register-write, dump and injection paths are unreachable (section 4) |
| suspend / resume | AP_SLEEP 0 -> 1 pulse; `MSG2SSP_AP_STATUS_RESUME` | as 4.9 `ssp_suspend()`/`ssp_resume()` |
| `/dev/ttyBCM` open | `enable_irq_wake(HOST_REQ)` (software wake mask) | as 4.9. The EINT wake mask register itself is S3 |

No PMIC register other than L37CTRL bits 7:6, no voltage, no other rail, no storage, no `/efs`
and no hub flash is ever written. The BCM47752 has no flash: ROM + RAM patch (design 1.6).

## 4. Hard guards and the owner's mitigations, with their log lines

| # | Guard | Where | Log |
|---|---|---|---|
| G1 | Build guard, `scripts/crownlte-shub-guard.sh s2`, runs before every hub object: no `update_mcu_bin forced_to_download ssp_dl bootloader request_firmware* mcu_update bbd_urgent_patch bcm_filsafe_reset_CPU bcm_reg32Iwrite RegWrite`, no kernel file I/O (`filp_open vfs_read/write kernel_read/write kernel_read_file* set_fs get_fs KERNEL_DS`), no `bbd_reliable bbd_sio bbd_ssi_spi_debug_write ssp_data_injection`; the only patch file is `bbdpl/q_os/bbd_patch_file_crown.h` | Kbuild | `GUARD drivers/sensorhub (s2)` |
| G2 | `/dev/bbd_patch` is created only if `bbd_patch[]` is 851,283 bytes with sha256 `5568dff066916b1092f4e5971bf400731eea0800abc08177d15410a808020537` and its header names `AsicVersion=0x004775B0`, `Name=bcm_sensorhub_a1`, `Type=Application`, `PatchAddress=0x00800161`. Verified offline: the header compiles to exactly that | `bbd.c` | `[SSPBBD] bbd: patch sha256 ok (...)` or `bbd: patch hash mismatch ... refusing: no /dev/bbd_patch` |
| G3 | `bbd_patch` and `bbd_sensor` have no `.write` (a write fails with -EINVAL, as on 4.9); since R13 F3 their open mode is not checked (lhd opens `bbd_sensor` O_RDWR); the control write is NUL-terminated | `bbd.c` | none |
| G4/G5 | One allowlist in `bcm_spi_sync()`, the only path to `spi_sync()`. Stream frames pass (kernel-built control byte). Debug frames must be the 4.9 indirect read of the 4 HSI blocks (8 + 12 bytes), the HSI_ERROR_STATUS read (3 + 4) or its W1C (4). Anything else: WARN_ON_ONCE, -EPERM, not sent. The generic register writers, the ROM GetVersion RPC, the failsafe reset and the RNG debug read are gone. lhd's `SSI/PZC/RNG/SSP/BBD:DEBUG=1` and `SSP:DEBUG_TIME=1` controls are refused | `bcm_gps_spi.c`, `bcm_gps_regs.c`, `bbd.c` | `SSI frame refused by the S2 allowlist`; `bbd: control "..." refused` |
| G6 | lhd binary and config pinned: build time (`gen_payload.py SHUB_S2=1`) and boot (manifest + `/crownlte/shub-pins`, PID1 stage `shub-pins`); lhd.conf must have `LhePatch=/dev/bbd_patch`, last `LheMaxMcuResetTries=3`, the 4.9 GPIO paths and no `UrgentPatch` | rom-ram | `crownlte-romram: shub pin /vendor/bin/hw/lhd 318024 bytes sha256 b31c1080...: ok` (and lhd.conf) |
| G7 | No kernel file I/O. Calibration loaders read the write-once RAM import. Calibration the hub sends back (gyro, mag) stays in RAM. Light coefficients come from the in-kernel table (identical to what 4.9 wrote to `predefine*`). MCU, register and PCM dumps are not stored. Calibration values are not logged | factory/*, ssp_* | `efs_cal/... imported`, `... kept in RAM only (/efs is not written)` |
| G8 | PMIC: the S1 exact-rail policy, unchanged; `mcu_power` is its only S2 user | `acpm_mfd.c` | `ACPM-MFD: shub rail update reg=0x6e ...` |
| M1 | Factory/self-test/register-write/injection off. `sensors_register()` creates only `name`, `vendor`; on `ssp_sensor`: `enable ssp_flush ssp_control mcu_rev mcu_name sensor_state reset_info bcm_minidump`; on `hidden_hole`: `hh_check_coef` (the HAL writes it to resend the light coefficients) and read-only `hh_ext_prox_th`. So `mcu_reset` (a read resets the hub), `mcu_test`, `mcu_sleep_test`, `enable_irq`, `sensor_dump`, `thermistor_channel_*`, every selftest/calibration/raw/register attribute and the barcode emulator do not exist. No `/dev/ssp_data_injection`. `/dev/ssp_sensorhub` forwards only context-library instructions (0xB1, 0xB2, 0xC1, 4, 5) and the 4.9 range-checked status notices; 4.9 forwarded any other first byte to the hub as a raw command | `sensors_core.c`, `ssp_sysfs.c`, `ssp_sensorhub.c` | `[SENSOR CORE] <dev>: N attributes, M factory/test attributes not created (S2 policy)`; `instruction 0x.. refused (S2 allowlist)` |
| M2 | Rate-limited resets (R13 F4: never a per-boot end). Kernel hub resets (LHD kill or RESET_REQ, from the debug timer, transfer timeouts or the 10 s patch timer): 3 per 5 min, then a backoff of 1 min doubling to 5 min. LDO37 "on": 4 per 60 s, then 30 s doubling to 5 min. A quiet window lowers the backoff. The LHD killer holds a pid reference (no use-after-free). lhd's own limit is 3 (pinned conf) | `bbd.c`, `acpm_mfd.c`, `crownlte_backoff.h` | `bbd: reset request from sensor hub (#n this boot, ...)`; `more than 3 hub resets in 300 s: backing off for N s`; `hub reset request deferred: backoff, retried in N s` (R14: a refused reset is retried when the backoff ends, unless superseded) |
| M3 | Calibrated from a read-only RAM copy of /efs. The HAL reads `/efs/FactoryApp/{version,predefine*}` from the read-only tmpfs. The kernel gets `gyro_cal_data` (25 B) and `baro_delta` (1 B) through `efs_cal/`: each slot accepts one write of the right size, nothing after `seal` or after the first hub init, and only root (0200) can write. `calibration_data` and `hw_offset` are absent on this phone (4.9 ran accel cal 0,0,0 too) | `crownlte_shub_s2.c`, rom-ram | `efs-ro: kernel cal gyro_cal_data: 25 bytes ok`; `efs_cal sealed (writer): 2 of 4` |

| G9 | Trusted lhd only (Sol R1 #3a, R2 #2/#4). Setup: only global pid 1 may name the setup task (`setup_task`, write-once), and only that task may hand over the lhd identity (`trusted_lhd`) and the calibration (`efs_cal`). `/dev/ttyBCM`, `/dev/bbd_sensor`, `/dev/bbd_control` and `/dev/bbd_patch` open only if: the identity was handed over; the caller's euid is gps (1021, the vendor `init.gps.rc` user of lhd); `get_task_exe_file()` is exactly that inode (`s_dev` + `i_ino`) on a read-only superblock; the caller is a direct child of the setup task (Android init); `kernel.yama.ptrace_scope` >= 2; no thread of it is traced; and no other process or earlier execution holds a hub node. On success the open is bound to this execution (its `mm`, held with `mmgrab`), and the process is made non-dumpable. ttyBCM has one opener. Every read/write on those nodes, and every store to `/sys/bbd/*`, re-checks: the caller is that thread group; it has the same `mm` (no exec since); its executable is still the pinned inode on a read-only mount; the scope is >= 2; and it is untraced. **What it guarantees:** no other executable, uid, parent, process or later execution can open or use the hub nodes, including through inherited, passed or exec-surviving FDs; the executable is the file whose sha256 the setup task checked (b31c1080...), and it cannot have changed since because its ext4 mount is read-only; no process without CAP_SYS_PTRACE can attach to lhd or read/write its memory at any point of its life (ptrace model below). **What it does not:** see "What remains" below | `crownlte_shub_s2.c` `setup_task_store()`, `s2_writer_is_setup()`, `crownlte_shub_s2_trusted_open()`, `crownlte_shub_s2_trusted_io()`; `bbd.c` open/read/write/sysfs; `bcm_gps_spi.c` read/write; rom-ram `shub_authorize()` (init.c), `rr_shub_setup_ok()`, `rr_shub_trust()` | `setup task authorised by global pid 1: global pid N`; `shub setup task authorised by global pid 1: outer_pid=N errno=0` (init.c); `shub setup: this task is authorised`; `trusted lhd identity set by PID1`; `<node> open by pinned lhd pid P (...; child of the setup task, untraced, now non-dumpable): ok`; `... refused: <reason>`; `<node> I/O by pid P (...) refused: <reason>` |
| G10 | **Since R13 F2:** the content rules below run in audit mode by default: forwarded, counted, and each new rpc id logged once (`ttyBCM TX audit: ...`). Only framing integrity and the buffer/ring bounds are enforced. DT `samsung,shub-tx-enforce` restores the original rules, and the write then reports the bytes consumed (enforce: -EPERM). Original text: ttyBCM TX policy (Sol R1 #3b). lhd's byte stream is reassembled into transport frames, and only accepted frames reach the TX ring. A frame is accepted if it is well formed (escapes, size, CRC, only the 10 known flag bits). Every RPC id must be in the 4.9 host->chip codec set: 0..31 `IRpcA..IRpcL`, 32 `IRpcSensorRequest`. 33 (`IRpcSensorResponse`, chip->host) and ids >= 34 are refused. Every `IRpcSensorRequest` must be an SSP packet the kernel itself queued on `/dev/bbd_sensor`, alone or as a size-prefixed run, each used once, so M1's exclusions also hold on this path. An internal packet must be <= 16 bytes, or inside the patch download window (`BBD:PassThru=1`..`=0`, after lhd opened `/dev/bbd_patch` in it, <= 851,283 bytes in all). Outside frames only autobaud bytes (0x80) pass. Anything else is dropped and the `write()` fails with -EPERM. Host test `tools/testing/crownlte/shub-tlf-test.sh`: 17 cases PASS, including the 4.9 ROM GetVersion frame forwarded byte for byte, which validates the CRC/flag parsing against real chip traffic | `bbd_rpc_lh.c` `bbd_tl_filter_tx()`; `bbd.c` relay ring, download window | `ttyBCM TX refused: <reason> (<value>)` (ratelimited); `patch download window open/closed (...): N internal data packets, B bytes; M matched the pinned blob ...`; `ttyBCM TX policy: F frames forwarded, R items refused, A autobaud bytes` |
| R1-1 | `LHD:STOP` reset info is bounded and always terminated (writer, `makeResetInfoString()`, both sysfs readers, the debug print), serialised by `ssp_reset_info_lock` | `ssp_bbd.c`, `ssp_sysfs.c`, `ssp_debug.c` | `LHD:STOP info truncated to N bytes` |
| R1-2 | One `xfer_lock` around every SSI transaction; open and close quiesce HOST_REQ and the worker; the IRQ is enabled only after a complete open | `bcm_gps_spi.c` | (lockdep: `bcm_spi_sync()` asserts the lock) |
| R1-4 | Probe: full init, then `request_irq(IRQF_NO_AUTOEN)`, then `misc_register()`, then `bbd_init()` | `bcm_gps_spi.c` | `[SSPBBD]: Probe OK` after the registration |

Residual risks:
- Design section 6: from the kernel it cannot be proven that lhd's proprietary RPC set has no
  non-volatile command. This is mitigated because the lhd binary, lhd.conf and the patch are
  byte-identical to what the owner's 4.9 runs on every boot (G2, G6), because only that lhd can
  write (G9), and because G10 narrows what it can send.
- **What G10 cannot classify.** There is no protocol description; the only sources are the 4.9
  bridge (`bbd_rpc_lh.c`) and lhd's strings:
  - The meaning of RPC ids 0..31. The 4.9 source names them only `IRpcA..IRpcL` (A..L classes,
    1-5 methods each); they are the GNSS/LHE engine RPCs. G10 lets all of them through, so a
    persistent-state, OTP or factory operation hidden inside them cannot be recognised. lhd's
    strings show a factory interface (`lhe_factory.cpp`, linked in) and "urgent"/"forced" patch
    paths (`UrgentPatch=`, `checkForcedPatch`, `OnDirectPatchDownload`). The pinned lhd.conf has no
    `UrgentPatch` and `/dev/bbd_urgent_patch` does not exist (G3), but whether a GNSS RPC can
    reach factory functions is unknown.
  - The internal-packet (transport/ROM firmware downloader) command set. G10 only bounds it: size,
    window, `/dev/bbd_patch` opened, byte budget. Binding each downloaded byte to the pinned blob
    needs the downloader's packet format. The kernel measures it and has an enforce mode (below),
    off by default until the first hardware log shows the format.
  - The BCM47752 has no flash (design 1.6). A non-volatile target would be OTP/eFuse inside the
    chip, and no such RPC could be identified.
- G10 encodes three assumptions about lhd's traffic, each checked only by the first hardware
  run. Each refusal is logged with its reason, so a wrong assumption shows up in the log; the
  only cost is that the hub does not come up:
  - `IRpcSensorRequest` carries the queued `{size, SSP packet}` bytes, or a run of them;
  - runtime internal packets are <= 16 bytes;
  - lhd uses no RPC id above 32.
- The setup task (Android init after the exec) is trusted to start the right lhd. Owner decision
  (2026-11-14): command meanings stay unclassified, as on 4.9; only the pinned lhd launched by
  the trusted setup talks to the hub, through G10's transport checks and size limits.

### Hub sessions (Sol R4)

A session is one execution of the pinned lhd: its thread group (`struct pid`) and its address
space (`mm`), both held. The core logic is in `crownlte_shub_session.h` (pure functions, host-tested);
`crownlte_shub_s2.c` wraps it with the kernel objects.
- Every open hub file holds a reference to its session: `/dev/ttyBCM` through
  `struct bcm_spi_file` in `private_data`, the `bbd_*` nodes through `private_data` itself.
  Exactly one session is current.
- An open that passes every G9 check:
  - joins the current session if it is the same execution;
  - starts a session if none exists;
  - is refused while another *live* execution holds the hub.
- A session is alive only while some thread of its own thread group, not exiting, still runs on
  the recorded `mm` (Sol R5 #2). So it is dead when lhd exited, or exec'd (its threads now run a
  new `mm`), even if a CLONE_VM child, a not-yet-exec'd vfork child or anything else still uses
  the old `mm`. A dead current session is retired:
  - at the next legitimate open (the replacement lhd has already passed every check, so no other
    process can trigger it);
  - or by a watchdog work that checks the current session once a second.
- Retirement runs under the session mutex (lock order: session -> trust -> transport) and resets
  everything before a new session can start:
  - `bcm_spi_session_retired()`: HOST_REQ off and the IRQ synced, rx/tx work cancelled, the wake
    disabled, both rings and the TX policy emptied under `xfer_lock`/`wlock`/`rlock`, MCU_REQ low,
    the single-opener slot freed;
  - `bbd_session_retired()`: first `ssp_bbd_session_retired()` (Sol R5 #3: SSP generation bumped
    and SSP disabled under `comm_mutex`, MCU-ready and SSP-reset works cancelled, pending list
    cleared, so no SSP producer refills anything below and no old MCU-ready work can enable SSP
    again); then node busy flags and read rings cleared, the LHD-killer timer and work always
    stopped and its pid dropped, the relay ring cleared, the download window closed. SSP stays off
    until the next `ESW:READY` of the new session. The generation bump also marks the hub
    resetting and clears the timeout counters; hub resets check the generation under
    `comm_mutex` together with their side effects (Sol R6 #1), so none reaches the new lhd. The
    MCU-ready completion is gated the same way (Sol R7 #1). The bump also refreshes the
    `check_wait_event()` stamps and resets the old hub's receive leftovers: packet assembler,
    `pktErrCnt`, an unconsumed `INIT_DONE`. Requests from works the old hub's messages queued
    carry its generation and are refused afterwards (R7 audit).
- Stale files (of a retired or ended session):
  - I/O refused (`stale descriptor of a retired session`), poll returns POLLERR (all four node
    types; `/dev/bbd_patch` got a poll in R5 and its wait queue in R6, so pollers, EPOLLET
    included, are woken by the retirement; since R7 every poll registers its waiter before the
    session check, so a retirement between the two is not missed);
  - release goes through `close_begin()`/`close_end()`, serialised with retirement, tears
    nothing down, and only drops its own reference.
- The session ends normally when its last file closes. Since R5 (#4) that runs the same full
  cleanup as a retirement, under the session mutex, before a new session can start. A `/sys/bbd`
  store counts as a file while it runs (`crownlte_shub_s2_io_hold()`), so no store acts after
  the cleanup.
- The ttyBCM worker (Sol R5 #1) never runs unbounded: it checks `busy` before each SSI
  transaction, does at most 64 passes per run (then requeues itself), and pauses RX while lhd's
  read ring is full instead of spinning on a high HOST_REQ. A read by lhd resumes it. So
  `cancel_work_sync()` in retirement, close and suspend always returns after at most one SSI
  transaction.

Host test (`shub-tlf-test.sh`), the scenario Sol described in R4: lhd A opens three nodes, its
child C inherits them, A dies, B retires A's session and starts its own. The stale files are
refused for C and for B. Their release changes nothing of B's session. B's own closes end it.
Treating every file as live (the R3 global count) fails 5 of the 24 steps.

R5 liveness test (15 steps) on `shub_sess_alive()` with the inputs the kernel collects per thread
(current `mm`, `PF_EXITING`): single and multi-threaded lhd, exiting main thread, all threads
exiting, thread group gone, lhd exec'd while a CLONE_VM child keeps the old `mm` (the R5 case,
which the R4 rule called alive), exec from a non-leader thread, zombie leader, lhd waiting in
vfork(), unrelated `mm` users, and the resulting retire/refuse decisions. Ignoring the thread's
`mm` fails 5 steps; ignoring `PF_EXITING` fails 1. R5 store-hold test (5 steps): a store held
during lhd's last close keeps the session until the store releases it, and then ends it.

What only the kernel on hardware can show (not host-testable; the code is reviewed, not run):
- the worker against a real HOST_REQ: the RX pause with a full ring and its resume by a read, the
  64-pass requeue, and `cancel_work_sync()` returning while the chip keeps HOST_REQ high;
- `for_each_thread()` on real tasks: that lhd's exec, exit and a CLONE_VM child give the
  expected verdicts (the expected log lines are in section 7);
- the SSP generation stop against a real MCU-ready work in flight (the 2 s `mcu_init_done` wait
  and the init retries), and a real transfer timeout's reset work or debug-timer reset racing a
  session change (the protocol itself is model-checked, see Sol R6 and R7), and an MCU-ready
  work paused in its init retries across a session change;
- the RX decoder resets with the real chip (R8 S3):
  - a ttyBCM reopen against a running hub keeps routing its reliable sensor responses to SSP;
  - after LDO37 on or a new patch, the first reliable packet sets the base;
  - the routing logic is host-tested on the real decoder code, but the chip's actual sequence
    numbering after a restart is not observed;
- the request protocol under real timeouts (R8): a timed-out request is freed exactly once,
  and an aborted transfer reports a failure (the ownership rules are model-checked);
- lockdep on the R6 reset path (`comm_mutex` now held across `bbd_mcu_reset()`): no splat expected
  (the order matches `bbd_do_transfer()`), but only a run with lockdep proves it;
- the final-close cleanup with the vendor lhd: lhd closes all nodes only when it exits, so each
  lhd exit logs one `SSP stopped for the hub session change` and one `bbd: state reset` line.
  If lhd turns out to close every node in a normal flow (e.g. between download and runtime), the
  hub would restart there; the log shows it.

### ptrace model (Sol R3 #1)

On 4.9 SELinux is enforcing, and the policy keeps gpsd, gllogd and other same-uid domains away from
lhd. ROM-RAM runs permissive, so 6.12 needs another barrier, active before lhd's first instruction:
- `CONFIG_SECURITY_YAMA=y` (Yama was already listed in `CONFIG_LSM`, but was not built). Default
  scope 1 (relational).
- The real init (global pid 1) writes `2` to `/proc/sys/kernel/yama/ptrace_scope`
  (`shub_lock_ptrace()`) right before `clone()` creates the container that becomes Android. At
  that point no Android process has run, so every lhd start and re-exec begins under scope 2.
- Scope 2: every access in PTRACE_MODE_ATTACH needs CAP_SYS_PTRACE (in the target's user
  namespace). Yama decides this inside ptrace admission itself (`ptrace_attach()` under
  `cred_guard_mutex`), so there is no window. The covered accesses:
  - `PTRACE_ATTACH`/`SEIZE`;
  - `/proc/<pid>/mem` (`proc_mem_open()`), `process_vm_readv`/`writev` (`mm_access()`);
  - `pidfd_getfd`.

  `PTRACE_TRACEME` needs a parent with CAP_SYS_PTRACE.
- The driver re-checks the scope at `setup_task`, on every open and on every I/O. If root lowers
  it, the hub stops.

**What remains:**
- A process with CAP_SYS_PTRACE can still attach or write lhd's memory: root (adbd with
  ADB_ROOT=1, Android init, root shells).
- So can a root process that first lowers the scope and raises it again between two hub I/Os.
- So can anything with CAP_SYS_ADMIN/kernel write access (modules, `/dev/mem` if present,
  remounting vendor).

All of this is the root boundary, the same as on 4.9 with root. Scope 3 (no attach at all, not
reversible) would also stop root ptrace. It is not used: it would make every debugger and crash
dumper unusable until reboot, and root has other ways in anyway.

**Effects of scope 2 during a trial:**
- Android's `crash_dump` attaches to the crashing process with PTRACE_SEIZE.
  - For root crashers it is root and keeps working.
  - For crashers that are not root (apps, system_server, HALs) the attach is refused: no tombstone
    and no backtrace in logcat. The process still dies as before, and the abort message stays in
    logcat.
- `strace`, `gdb` and `simpleperf --app` as a non-root user stop working.
- `adb root` shells (CAP_SYS_PTRACE) are not affected.

### Enabling patch-content enforcement

### Enabling patch-content enforcement

`bbd_dlw_account()` (`bbd.c`) checks every internal data packet in the download window (> 16 bytes)
with `bbd_blob_follow()` (`bbd_rpc_lh.c`, host-tested):
- it looks for a header length k (0..31) such that `payload[k..]` equals the decoded pinned blob
  (416,468 bytes) at the next offset. The first match needs >= 16 data bytes, and k is then fixed;
- after that, any positive data length that stays inside the blob counts, so a short last packet
  matches;
- it then advances the offset.

Measure-only (default, r2 DTB): mismatches are only counted. Enforce (DT
`samsung,shub-patch-enforce;` on `sensorhub@0`): a packet that does not continue the blob is refused
(`ttyBCM TX refused: download data does not continue the pinned patch, len (n)`). The download then
fails, and lhd retries within its bounded resets.

The boot log states the mode (`bbd: patch download content check: measure-only ...`). The hardware
log confirms the format when the window-close lines read:

```
[SSPBBD] bbd: patch download window closed (BBD:PassThru=0): N internal data packets, B bytes; N matched the pinned blob (header K bytes), 0 did not (first 0 bytes); next blob offset 416468 of 416468; mode measure-only
[SSPBBD] bbd: patch download format: ordered slice of the pinned blob (enforce mode can be enabled)
```

That is: every data packet matched, all with the same header length K, and the matches covered the
whole blob in order with no gap. Then a DTB with `samsung,shub-patch-enforce` can be built for the
next trial. If the second line says "not shown to be an ordered slice", the downloader transforms
the bytes (hex text, compression, interleaved headers). Enforcement then stays off, and the first
packet sizes and mismatch counts in the line are the starting point.

## 5. Hash pins and artifacts

| Item | sha256 |
|---|---|
| RAM patch served by `/dev/bbd_patch` (851,283 bytes) | 5568dff066916b1092f4e5971bf400731eea0800abc08177d15410a808020537 |
| `bbd_patch_file_crown.h` | 27defc4f0f9b4b50525f523b33288fd10e26812b3ea9edcc3363ad926f6596c4 |
| `/vendor/bin/hw/lhd` (318,024 bytes) | b31c108021a42b641dfd09bf3b0c94b593c5a4fd5092a54f1d6df378d3931032 |
| `/vendor/etc/sensor/lhd.conf` (1,263 bytes) | 19a120f1b0076fa1491d8a254394879bc8fc9b767fdcd97fbb155f413d73eb0d |
| Image (r18: 8bcc6bb1a, `/mnt/ssd/shub/out`) | 6b4a2e8f7900a9630239275b4f2fcaa94ac46272ef7fd120b90f5adaca02a87c |
| config (`crownlte-shub-s2.config` = `out/.config`; R3: + `CONFIG_SECURITY_YAMA=y`, nothing else) | 4cf3fb2a4b61093aca2fc8dd440658303ba59f28e434ef4ee9db3b6e3948c90b |
| DTB `exynos9810-crownlte-romram-v23a-int7-shub-s2.dtb` | 9a2447f6681a0268c411a310f605dcc7c0830ac2fa729141d92d225945757a6e |
| ramdisk `rom-ram/build-36/diagnostic-initramfs.cpio.gz` (32396aa) | 4d68ab5e349575a7a1c10cbb4d426e4b68c425e42cda7677804e8e2c0631948b |
| build-36 manifest.txt / efs-ro list / shub-pins (unchanged from build-33) | 31177ce4... / 1e6189e5... / 583e53a0... |
| loader (shim bbea959, rebuilt per pack; r18) | 38e9cf6ed48d08d5284318310a3b61be0133ecc9e602d93d5c570cf67dc6a0ed |
| `rom-ram/pack-romram-shub-s2-r18/recovery.img` | 913b1fe275bdfc0353db08a69d6a41176da3833d61ae7a1325501afca2deab57 |
| `pack-romram-shub-s2-r18/manifest.json` | d1ada44799ebb78988dcae744c7ed967452001f402569d6373f220d2fb3bfe14 |

Superseded (do not flash): `pack-romram-shub-s2` (recovery c90e787d..., ramdisk build-33
864823d3...), `pack-romram-shub-s2-r1` (recovery 4085d87b..., ramdisk build-34 0579522c...;
its setup writes always failed, Sol R2 #2), `pack-romram-shub-s2-r2` (recovery 7dad31eb...,
ramdisk build-35 210c3273...; no ptrace lock, Sol R3), `pack-romram-shub-s2-r3` (recovery
0d726884...; restart could stay blocked, Sol R4), `pack-romram-shub-s2-r4` (recovery
23305e3e...; retirement could hang on a full read ring, exec + CLONE_VM missed, old MCU-ready
work and LHD killer could outlive a session, Sol R5), `pack-romram-shub-s2-r5` (recovery
8fff6ffa...; a running reset work could outlive a session change, Sol R6),
`pack-romram-shub-s2-r6` (recovery fe7f0af2...; a stale MCU-ready completion could clear the
replacement's guard, Sol R7), `pack-romram-shub-s2-r7` (recovery e38dcc85...; request
leaks, published partial big data, reliable state reset at reopen, descriptor cursor, Sol R8)
and `pack-romram-shub-s2-r8` (recovery f0305d6d...; dropped write payload reported as success,
unmatched answers misparsed, link reset on idempotent power writes, non-atomic RX reset, Sol R9)
`pack-romram-shub-s2-r9` (recovery ae388492...; READ answer length not checked, ESW:READY
reset outside `xfer_lock`, X1/X2), `pack-romram-shub-s2-r10` (recovery cca8a3b1...; READ skip
without an assembler reset, link reset missed on PMIC errors, Sol R10),
`pack-romram-shub-s2-r11` (recovery f12b0b81...; deferred link reset could overtake a power op or
a session change, Sol R11) and `pack-romram-shub-s2-r12` (recovery 9e4a0b60...; Sol R12 APPROVED
but FAILED on hardware: the vendor lhd crash-looped on the S2 restrictions, see "r12 hardware
trial") and `pack-romram-shub-s2-r13` (recovery 338e63a9...; PASSED on hardware, superseded only
by the Sol R13 fixes: refused resets never retried, sysfs session ended at once, window snapshot,
patch measure), `pack-romram-shub-s2-r14` (recovery d3f5ac97...; PASSED on hardware,
superseded only by the Sol R14 fixes), `pack-romram-shub-s2-r15` (recovery 19b654dd...; PASSED
on hardware, superseded only by the Sol R15 teardown fix) and `pack-romram-shub-s2-r16` (recovery
51605960...; PASSED on hardware, superseded only by the Sol R16 teardown-gate fix) and
`pack-romram-shub-s2-r17` (recovery f4e750b0...; PASSED on hardware, superseded only by the Sol
R17 `enable_irq=0` fix). r18 uses the same ramdisk as r3-r17 (build-36).

Pack: `/mnt/ssd/shub/pack-s2-r18.sh` (`KO=/mnt/ssd/shub/out`, the S2 DTB, `SHIM=bbea9590b`,
`RAMDISK=rom-ram/build-36/...`, parent a8198be0, restore RECOVERY 8763860c). Ramdisk:
`rom-ram/build-36/BUILD-CMD.txt` (`ADB=1 ADB_ROOT=1 ADB_PUBKEY=... EFS_RO_DIR=/mnt/ssd/shub/efs-ro-s2
SHUB_S2=1`). The EFS_RO dir (`/mnt/ssd/shub/efs-ro-s2`, mode 0700) holds the build-32 BT/Wi-Fi files
plus 19 FactoryApp files taken from `EFS.img` 20261105-215828 (add9ce72...), which was mounted
read-only and then deleted. **The ramdisk and recovery.img contain device data (MACs, sensor
calibration): mode 0600, never publish.**

Build: `make O=/mnt/ssd/shub/out ARCH=arm64 LLVM=-18 Image`; 0 warnings outside bcmdhd. W=1 is
clean for every new or changed object (`drivers/sensorhub/brcm/**`, `drivers/gps/sec_gps_bcm47531.o`,
`drivers/iio/industrialio-buffer.o`). The DTB adds no dtc warning over S1, the S1 DTB still
rebuilds byte for byte (8dd5a0de), and the decompiled S1 -> S2 diff is only the nodes named in
the DTS commit. The ramdisk host test passes (manifest positive/negative, efs-ro 21 files
positive, wrong-sha negative). `tools/testing/crownlte/shub-tlf-test.sh` (TX policy): all PASS
(17 frame cases, 9 R2 #3 ring checks, 30,752 exhaustive split/ring cases, 12 patch-content
compare cases, a 24-step hub session lifecycle, a 15-step session liveness test, a 5-step store
hold test, the R6 reset protocol model with 4 mutations, the R7 MCU-ready completion model
with 4 mutations, the R8 request ownership model (R8 vs R7), a 12-step RX decoder reliable-sequence
test, an 8-step big-data descriptor test, the R10 link-reset-owed test over 33,824 power-write
sequences, the R11 power-op race model, the R14 deferred-reset and patch-measure tests, the R15
reset-retry model, the R16 teardown-order model, the R17 teardown-gate model with four
scenarios and the R18 `enable_irq` vs debug-work deadlock model). The guard `scripts/crownlte-shub-guard.sh s2 drivers/sensorhub` passes.

## 6. Expected PASS

Serial / `dmesg` (boot), in this order:

```
ACPM-MFD: write policy sealed: ... shub_rail=1 ...
crownlte-gps-bcm47531 gps: GPS_PWR_EN driven 0 (standby); /sys/class/sec/gps/GPS_PWR_EN/value writable through the in-kernel claimant only
spi20.0: shub s2: bus ok: sw_conf=0x2 usi_con=0x0, spi mode 3, 25000000 Hz
[SSPBBD]: Probe OK. irq=<n>, priv=...
[SSPBBD] bbd: patch sha256 ok (5568dff0...0537, 851283 bytes; AsicVersion 0x004775B0, bcm_sensorhub_a1 at 0x00800161, RAM only)
BBD:bbd_init(<major>,1) registered /dev/bbd_sensor      (,2 bbd_control, ,3 bbd_patch)
spi20.0: shub s2: mcu_power -> LDO37 via ACPM exact-rail policy (allowed; L37CTRL=0x2c), GPS_PWR_EN claimed (...)
spi20.0: shub s2: efs_cal: write-once import of the /efs/FactoryApp sensor calibration (...)
[SSPBBD] AP SLEEP driven 1
[SSP] shub s2: iio accelerometer_sensor  record 14 bytes (4.9 table 14) ok      (26 lines, all "ok")
[SENSOR CORE] ssp_sensor: 8 attributes, 7 factory/test attributes not created (S2 policy)
[SSP_IRQ]: SHUB_INT irq not used in S2 (no HIFI timestamp IRQ)
[SSP]: ssp_probe - probe success!
crownlte-romram: shub pin /vendor/bin/hw/lhd 318024 bytes sha256 b31c1080...: ok
crownlte-romram: shub pin /vendor/etc/sensor/lhd.conf 1263 bytes sha256 19a120f1...: ok
crownlte-romram: efs-ro: 21 files, sha ok
[SSP] shub s2: efs_cal/gyro_cal_data imported: 25 bytes (...)
[SSP] shub s2: efs_cal/baro_delta imported: 1 bytes (...)
crownlte-romram: efs-ro: kernel cal fed 2 of 2, import sealed (errno=0)
[SSP] shub s2: efs_cal sealed (writer): 2 of 4 calibration files imported, no further imports
[SSPBBD] bbd: patch download content check: measure-only (DT samsung,shub-patch-enforce absent)
<init.c> shub ptrace lock: kernel.yama.ptrace_scope := 2 errno=0, reads 2 (needs >= 2 before Android starts)
<init.c> shub setup task authorised by global pid 1: outer_pid=<N> errno=0
[SSP] shub s2: setup task authorised by global pid 1: global pid <N> (start ... ns)
crownlte-romram: shub setup: this task is authorised by global pid 1
[SSP] shub s2: trusted lhd identity set by PID1: dev <M>:<m> inode <I>
crownlte-romram: shub trust: pinned lhd dev <M>:<m> inode <I> handed to the kernel (errno=0)
```

The `setup task authorised` lines come before the `efs_cal ... imported` lines in time. The
kernel's "set by PID1" wording means the authorised setup task.

When lhd starts (Android class main), the 4.9 sequence (LOG49 753-1604) appears:

```
[SSP] set_mcu_power: enable vdd_mcu_1p8(0), is enabled 0 (LDO37 via ACPM exact-rail: L37CTRL=0x2c, GPS_PWR_EN=0, ret 0)
ACPM-MFD: shub rail update reg=0x6e val=0xc0 mask=0xc0 0x6e 0x2c -> 0xec ...: 0
[SSP] set_mcu_power: enable vdd_mcu_1p8(1), is enabled 1 (... L37CTRL=0xec ...)
crownlte-gps-bcm47531 gps: GPS_PWR_EN := 1 (userspace, via claimant shub-s2)
[SSP] shub s2: session 1 started for lhd pid <P>
[SSP] shub s2: bbd_control open by pinned lhd pid <P> (.../vendor/bin/hw/lhd; child of the setup task, untraced, now non-dumpable): ok, session 1
[SSP] shub s2: ttyBCM open by pinned lhd pid <P> (...): ok
bcm_spi_open++ ... [SSPBBD]: SPI @ 12000: Full Duplex Strm mode, 2B Len, with FC, Frame Len 8192 : tx ctrl 58, rx ctrl 70
[SSPBBD]: REG HSI_CTRL  @ : ...          (4 lines, as S1)
bbd_control : BBD:PassThru=1 / [SSPBBD] PatchTimer Start / [SSPBBD] bbd: patch download window open
[SSP] shub s2: bbd_patch open by pinned lhd pid <P> (...): ok
[SSPBBD] ttyBCM TX audit: rpc id outside the 4.9 host->chip codec set 0..32 (46): forwarded (logged once)   (R13: also 43, and any other new id once)
[SSP] shub s2: bbd_sensor open by pinned lhd pid <P> (...): ok        (O_RDWR, as on 4.9)
bbd_control : BBD:PassThru=0 / [SSPBBD] Patch Done Timer Off
[SSPBBD] bbd: patch download window closed (BBD:PassThru=0): <N> internal data packets, <B> bytes; ...; mode measure-only
[SSPBBD] bbd: patch window rpc id 5: 455 frames, 416013 data bytes; 455 followed the pinned blob (header 6, blob skip 7 per frame), blob offset 416468 of 416468: the whole patch, in order   (seen on hardware in r14; r13 had "0 followed")
bbd_control : ESW:READY
[SSPBBD] Sensors of MCU are ready!
[SSP] MCU device ID = 85, reading ID = 85
[SSP] MCU Firm Rev : New = 19121600
[SSP] Set gyro cal data (imported) / [SSP] Set accel cal data (zero)
[SSP] initialize_light_colorid - finished: in-kernel predefine table version 180509 (...)
[SSP] batch <n>: delay ..., timeout ..., flag ..., ret ...        (HAL activity)
... 150 s:
[SSP] shub s2: report: iio devices 26 (static mismatch 0), buffers used N (bytes_per_datum mismatch 0)
[SSP] shub s2: report: hub state up, fw 19121600, resets 0, timeouts 0, ...
[SSP] shub s2: report: mcu_power 1, GPS_PWR_EN 1
```

The patch download must finish inside the 10 s LHD-killer window (4.9 needed ~1.0 s).

Over adb (read-only; ROM-RAM adb over NCM):

```
adb shell dmesg | grep -E "shub s2|SSPBBD|\[SSP\]|bbd|ACPM-MFD: shub|GPS_PWR_EN|SENSOR CORE"
adb shell getprop init.svc.lhd                         # running
adb shell ls -l /dev/ttyBCM /dev/bbd_sensor /dev/bbd_control /dev/bbd_patch /dev/ssp_sensorhub /dev/batch_io
adb shell ls /dev/ssp_data_injection                   # No such file or directory
adb shell cat /sys/class/sensors/ssp_sensor/mcu_rev    # BR0119121600,BR0119121600
adb shell cat /sys/class/sensors/ssp_sensor/sensor_state
adb shell cat /sys/class/sec/sensorhub/mcu_power /sys/class/sec/gps/GPS_PWR_EN/value   # 1 1
adb shell cat /sys/bus/spi/devices/spi20.0/efs_cal/status   # names/sizes only, sealed 1
adb shell 'for d in /sys/bus/iio/devices/iio:device*; do echo $(cat $d/name) $(cat $d/buffer/enable); done'
adb shell dumpsys sensorservice
```

PASS:
- `dumpsys sensorservice` lists the hub sensors: LSM6DSL accelerometer and gyroscope, AK09918
  magnetometer, LPS22H barometer, TMD4906 light and proximity, plus the fused ones (rotation
  vector, game rotation, step counter/detector, significant motion, tilt, pickup).
- With an app or `dumpsys` showing active connections, the recent events show live data: accelerometer
  |a| ~ 9.8 m/s^2 at rest, light changes when the sensor is covered, proximity near/far.
- `mcu_rev` = `BR0119121600,BR0119121600`.
- lhd stays up: one session per boot, no `lhd ... exited`, no `ASSERT in BbdCommon`.
- None of these: `SSI frame refused`, `ttyBCM TX refused`, an `open ... refused` or
  `/sys/bbd/... refused` for lhd, `hub reset request`, `backing off`, a WARN, BUG or lockdep splat,
  or `bytes_per_datum mismatch`.
- `ttyBCM TX audit` lines are expected (R13 F2). Record each audited rpc id: they are the vendor
  lhd's codec beyond 4.9's enumeration.
- Record the `patch window rpc id` lines (frames, bytes, blob follow). They show which RPC carries
  the patch and whether a later round can bind it to the pinned blob.

**Never** read `/sys/class/sensors/ssp_sensor/mcu_reset` (on 4.9 a read resets the hub). It does not
exist in S2, and the allowlist keeps it that way. Do not `cat` whole directories.

Expected noise: `sensors.grip.so` and `sensors.bio.so` find no device (other drivers); logcat errors
from the HAL for factory attributes that S2 does not create; the vendor rc `chown` of absent
`ssp_sensor/*` files fails; `/efs` chown/restorecon fails with EROFS (as build-32); SELinux denials
are not enforced (ROM-RAM is permissive).

## 7. Failure signatures

| Log | Meaning | State |
|---|---|---|
| no `bus ok`, `shub s2: bus check failed` | USI/SPI not configured | no bus access, no ttyBCM; sensors off |
| no `[SSPBBD]: Probe OK` and no S2 lines | probe still deferred: gps driver or ACPM policy missing | nothing powered |
| `patch hash mismatch, refusing` / `patch header lacks` | G2 | no `/dev/bbd_patch`; lhd cannot load the hub; sensors off |
| `crownlte-romram: shub pin ... MISMATCH`, stage `shub-pins` | G6: vendor image differs | ROM stage stops (deadline restart), lhd never runs |
| `mcu_power ... refused: LDO37 policy or GPS_PWR_EN claim` | DT/policy | rail stays off; lhd fails |
| `shub rail: more than 4 LDO37 on-requests in 60 s: backing off for N s` / `shub rail val 0xc0 refused: LDO37 on-request backoff, N s left` | lhd restarts in a loop (R13 F4) | the rail stays off for the backoff (30 s doubling to 5 min), then lhd's next start powers it again; never permanent. Find why lhd restarts |
| `GPS_PWR_EN := 1 (userspace) refused` | lhd raised nSTANDBY with LDO37 off | chip stays in standby |
| `PatchTimer Start` without `Patch Done` within 10 s, then `bbd: reset request ... lhd timer` | download too slow or stuck (6.12 PIO at 25 MHz) | lhd killed and restarted (rate-limited, R13 F4) |
| `SSI frame refused by the S2 allowlist` + WARN | a code path built a non-allowlisted frame (bug) | frame not sent |
| `bcm_ssi_tx @ FC Bwritten ... Fail` | flow-control retries (also seen on 4.9, LOG49 1334) | harmless unless persistent |
| `MCU_REQ_RESP timeout` / `completion is timeout` | hub not answering | debug timer resets the hub (rate-limited) |
| `more than 3 hub resets in 300 s: backing off for N s` / `hub reset request deferred: backoff, retried in N s` | M2 (R13 F4, R14) | no reset during the backoff (1 min doubling to 5 min); the refused reset runs when it ends (`reset request from sensor hub (#n this boot, ..., deferred)`); never permanent |
| `deferred hub reset dropped (<why>)` | the hub restarted or recovered, or the session changed, before the backoff ended (R14) | expected; nothing to do |
| `iio ... MISMATCH` or `bytes_per_datum ... !=` | IIO layout differs from 4.9 | HAL reads garbage or nothing |
| `instruction 0x.. refused (S2 allowlist)` | the HAL sent a non-library command to `/dev/ssp_sensorhub` | that context feature is off; note the value for review |
| `efs-ro: kernel cal: ... missing` / `REFUSED` | hub driver absent or the slot was rejected | uncalibrated (gyro/mag/baro offsets 0) |
| `shub setup authorisation: ... absent after 10 s` (init.c), or `shub setup: not authorised by global pid 1 after 10 s` | the hub driver's node was missing when the real init tried, or the write failed | nothing handed over, fail closed: sensors off, uncalibrated |
| `shub ptrace lock: ... errno!=0` or `reads 1`, then `setup_task: refused: kernel.yama.ptrace_scope is 1, needs >= 2` | Yama missing or the write failed | setup not authorised, so nothing is handed over: fail closed, sensors off |
| `<node> open ... refused: kernel.yama.ptrace_scope < 2` / `<node> I/O ... refused: kernel.yama.ptrace_scope < 2` | someone (root) lowered the scope after boot | hub stops until the scope is 2 again |
| `<node> I/O by pid P (...) refused: caller exec'd since the hub nodes were opened` / `... executable is not the pinned lhd` | an FD survived exec into another (or the same) executable | refused; the new execution is authorised only after all old nodes are closed |
| `<node> open ... refused: an earlier, still running execution of this process holds the hub nodes` / `another live process holds the hub nodes` | the holder of the current session is still alive | refused until it exits; then the next open (or the 1 s watchdog) retires it |
| `session N (lhd pid P) retired: execution ended ...; its K open descriptor(s) stay refused`, then `ttyBCM quiesced for the next session` and `bbd: state reset for the next session` | the previous lhd died or exec'd while a descriptor survived elsewhere | expected on such a restart; the new lhd starts session N+1 and redownloads the patch |
| `<node> I/O by pid P (...) refused: stale descriptor of a retired session` | a surviving descriptor of a retired session was used | refused (POLLERR on poll) |
| `session N ended: all hub nodes closed`, then `SSP stopped for the hub session change (generation G)` and `bbd: state reset for the next session` | lhd closed its last hub node (normally: lhd exited) | expected once per lhd exit (Sol R5 #4); during a normal run it means lhd closed every node, and the hub restarts with the next open |
| `MCU-ready work of an ended hub session dropped` / `hub session ended during MCU init: stopped` | the session ended while its `ESW:READY` init was queued or running | expected only around an lhd exit or restart; SSP stays off until the new session's `ESW:READY` |
| `/sys/bbd/<attr> open by pinned lhd pid P (...): ok, session N` | lhd wrote a `/sys/bbd` attribute before opening a hub node (R13 F1, as on 4.9) | expected once per lhd start (R14: this starts the lhd's one session, which its node opens then join; no `session N ended` before the nodes) |
| `/sys/bbd/<attr> open ... refused: <why>` | a `/sys/bbd` writer failed the first-open checks | refused (expected only for intruders) |
| `/sys/bbd/<attr> I/O by pid P (...) refused: the hub session ended` | lhd wrote a `/sys/bbd` attribute while its last hub node closed | refused; nothing acts after the cleanup |
| `MCU init completion of an ended hub session: no state change` / `MCU init give-up of an ended hub session: no state change` | an MCU-ready work outlived its session (Sol R7 #1) | expected only around an lhd restart; the new session's guard and SSP state are untouched |
| `partially received hub answer dropped (<why>)` | a request was mid-answer when the assembler reset (session change, hub ready, hub restarted, oversize packet) | its transfer fails; expected around lhd restarts or hub resets |
| `big library data (N bytes) discarded: <why>` / `big library data of an ended hub session discarded` | a big-library read failed or belongs to an ended session | not published; the HAL sees no data |
| `hub restart (<why>): RX link state reset, the next reliable packet sets the base` | `LDO37 on after off/unknown` (a reset is owed and the rail reads back on, R10-S2), or a patch download starts; not on an idempotent `mcu_power=1` while LDO37 verifiably runs | expected once per hub start; an extra one after a PMIC read error is intended |
| `unmatched hub answer skipped (opts O, N bytes; K so far)` / `unmatched hub write request skipped` | a hub answer arrived after its request timed out (R9 S2) | skipped; parsing continues; a growing K means the hub answers too late |
| `hub answer length N, request M (opts O): request failed, answer skipped (K so far)` | an answer's header length differs from its request (X1) | that request fails, the stream stays in sync; many of these right after ESW:READY would mean this firmware does not fill the header length (then X1 needs revisiting) |
| `bbd_send_packet failed(AP2HUB_WRITE)` | the sensor ring to lhd was full or the request's waiter left (R9 S1) | that write request fails at once |
| `big data descriptor truncated` / `big data type N not handled` | a malformed or unsupported big-data request from the hub | frame ends (truncated, counted as a packet error) / descriptor skipped |
| `request of an ended hub session dropped (generation G, now H)` | a big-data task or the timestamp sync queued by the old hub ran in a later session (R7 audit) | refused; expected only around an lhd restart |
| `reset request of an ended hub session dropped` (reset work, early check) or `... dropped (generation G, now H)` (the gate under `comm_mutex`) | a reset decided in the old session (transfer timeout or debug timer) ran after the session changed | expected only around an lhd restart; the new lhd is not touched |
| `bcm_ssi_rx @ not enough rx ring buffer(0, N)` (repeating only while lhd does not read) | lhd's ttyBCM read ring is full | RX paused (Sol R5 #1), TX continues, a read by lhd resumes it; persistent: lhd stuck, the LHD killer or the next session handles it |
| `setup_task: write by pid N (...) refused: only global pid 1` / `<file>: write by pid N refused: not the setup task authorised by global pid 1` | a process other than the real init / the setup task tried | refused (expected only for intruders) |
| `<node> open ... refused: no trusted lhd identity from the setup task` (and no `shub trust:` line, or one with errno) | G9 handover missing (setup not authorised, ramdisk without SHUB_S2) | fail closed: lhd cannot open the hub, sensors off |
| `<node> open ... refused: not started by the trusted setup task (Android init)` | lhd started by something other than Android init (e.g. a shell) | refused |
| `<node> open ... refused: traced` / `<node> I/O by pid P (...) refused: traced` | a tracer is attached to lhd | refused; lhd retries or exits |
| `<node> I/O by pid P (...) refused: caller is not the lhd that opened the hub nodes` | an inherited or passed FD used by another process | refused |
| `ttyBCM TX refused: download data does not continue the pinned patch` | enforce mode on, and a data packet differs from the pinned blob | download fails; lhd retries (bounded). Measure mode: only counted in the window-close line |
| `ttyBCM TX refused: no TX ring space for a frame/autobaud` | a writer did not honour the room (a bug); never expected | that item dropped, no overrun |
| `... open ... refused: euid is not gps / executable is not the pinned lhd / not on a read-only mount` | a process other than the pinned lhd tried a hub node | refused (expected only for intruders) |
| `... refused: another process holds the hub nodes` | a second lhd while the first still holds nodes (e.g. init restarted lhd before the old one closed) | retry after the old one exits; persistent: note for review |
| `ttyBCM TX audit: rpc id outside the 4.9 host->chip codec set 0..32 (<id>): forwarded (logged once)` | lhd uses an RPC id beyond the 4.9 enum (r12: 46, 43) | forwarded (R13 F2 audit); record the id. With DT `samsung,shub-tx-enforce`: `ttyBCM TX refused: ...` and the RPC is dropped |
| `ttyBCM TX audit: sensor request not queued by the kernel SSP driver / truncated rpc ... / rpc longer than the packet / internal data packet outside the patch download window ...: forwarded` | a content rule did not match lhd's traffic | forwarded and counted (audit); enforce mode drops it |
| `ttyBCM TX refused: bad frame crc / byte outside a frame / bad escape / unknown transport flag / frame too long` | stream not in the transport format (framing integrity, always enforced) | that item dropped; the write still reports the bytes consumed (R13 F5), lhd's transport retransmits |
| `LHD:STOP info truncated to N bytes` | lhd sent an over-long stop reason | stored truncated, harmless |
| SError/panic at boot | CHUB access fault (unlikely: S1 passed) | `panic=30` -> reboot to 4.9 |

## 8. Recovery

S2 is a standard ROM-RAM trial: RECOVERY only, BOOT stays 4.9. Nothing in S2 writes storage, `/efs`,
the hub's (non-existent) flash, or any PMIC register other than L37CTRL bits 7:6. Its only lasting
effects are RAM, GPIO levels, the LDO37 enable bit and the volatile patch in chip RAM.

- Normal: the trial ends with the DONE restart. The SoC reset and 4.9's own boot sequence (lhd:
  `mcu_power` 0 then 1, then a fresh patch download) bring the hub back to the 4.9 state.
- LDO37 left on at reboot: this is the 4.9 operating state while lhd runs; 4.9 lhd switches it off
  and on at start.
- Hub stuck: kernel resets and LDO37 "on" requests are rate-limited with backoff (at most 5 min
  between attempts), lhd's own limit is 3; nothing ends the hub for the rest of the boot (R13 F4).
- Kernel hang: CL0 watchdog (30 s) or `panic=30`. Stuck with no reset: hold Power + Volume Down
  for ~10 s; if the phone loops into RECOVERY, use Odin with bright-recovery.tar (RUN-SHEET).
- Driver unbound (e.g. the parent SPI controller): the hub stack tears itself down (R16). Since
  R17 it first waits for every hub syscall or store in progress and refuses every later one
  (`-ENODEV`). It logs `bbd: torn down (ttyBCM removed) ... wakelocks released ...`. A rebind
  logs `bbd: second probe refused`; the sensors stay off until reboot.
- `bbd_init failed N: probe failed and unwound (retryable)`: the probe failed before anything
  ran; a later probe (rebind, deferred probe) may succeed (R17).
- C2 is not armed (as S1): a failed trial cannot leave the quarantine record UNCLEAN and spends no
  trial token.
- After return: save the serial log, read `/sys/fs/pstore/pmsg-ramoops-0`, restore bright RECOVERY
  (8763860c) and wait for `boot=booted` before the next reboot.

## 9. Not in S2 (S3)

SHUB_INT IRQ and HIFI batching timestamps (gpa4 muxed EINT); the HOST_REQ EINT wake-mask register
(suspend wake by the hub); battery overheat notify; haptic motor callback; barcode emulator
(MOBEAM); thermistor sysfs; GNSS testing; a passive check that `sensors.grip`/`bio` tolerate zero
sensors.

## 10. Risks

- R1: the first stream-mode SSI on 6.12. Frames of up to 8 KB go through IRQ-driven PIO at 25 MHz
  (S1 sent at most 12 bytes per frame). A slow patch download hits the 10 s LHD killer (bounded).
- R2: the IIO compat hunk is untested on hardware. The kernel checks every record size statically
  and logs `bytes_per_datum` of the buffers in use at 150 s.
- R3: the first HOST_REQ IRQ (gpa1-7 alive EINT, level high) on 6.12.
- R4: the attribute and `/dev/ssp_sensorhub` allowlists may block something the HAL wants. Both log
  every refusal, so a follow-up can widen them deliberately.
- R5: calibration formats are taken from the 4.9 loaders (gyro 3 x s32 + 13-byte AKM block, baro as
  decimal text). The values are not logged, so checking them on hardware means comparing sensor
  output.
- R6: suspend while sensors run: the AP_SLEEP pulse works, but there is no HOST_REQ wake (S3).
  Missed events can cause timeouts and then (bounded) resets.
- R7: gpsd can start GNSS through lhd on a location request (no kernel write beyond section 3).
  G10 lets GNSS RPCs (ids 0..31) through unclassified.
- R8: the G10 TX policy's assumptions about lhd's traffic proved wrong on hardware (r12). Since
  R13 the content rules only audit, so the lhd boundary is the same as 4.9: the pinned lhd,
  launched by the trusted setup, through framing and bounds checks. The audit lines record what
  lhd really sends, for a later, informed enforce mode.
- R9: the write-path filtering adds a copy and a parse to every lhd write (frames <= ~4 KB). The
  10 s download window has a ~10x margin on 4.9's 1.0 s.
- R10: Sol R1 reviewed 14abe88b0 (CHANGES: 4 findings). Sol R2 confirmed R1 #1, #2 and #4 and
  raised #2-#4 (fixed in R2) plus the owner-policy BLOCKER (open). R2 is not re-reviewed and has
  not run on hardware.
- R11: Yama scope 2 (system-wide, from before Android) stops tombstones and backtraces for
  crashing non-root processes, and non-root debugging (section 4, ptrace model). Diagnosing a crash
  in this trial needs an `adb root` shell. The non-dumpable flag on lhd also stops same-uid tools.
  Intended.
- R13: Sol R5 accepted the R4 session design (per-file references, serialised stale release) and
  raised 5 findings, fixed in 21072b325 and 430b72cdc. Sol R6 accepted those and raised 2, fixed in
  b9b4c7a85. Sol R7 accepted those and raised 2, fixed with the audit findings in b80f55fcd. Sol R8
  confirmed those and raised 4, fixed with the related request-protocol defects in 6ab08f5d3. Sol
  R9 resolved three of them and raised 4, fixed in 3a23d7e68. The R9 fixes are not re-reviewed, and
  nothing has run on hardware (see "What only the kernel on hardware can show" in section 4).
- R14: until a dead session is retired (at most ~1 s via the watchdog, or at once when the new lhd
  opens), the transport of the dead execution may still run: an rx worker can fill the read ring
  that nobody reads, then pauses RX (R5 #1). Retirement stops it.
- R15: the final close now runs the full cleanup (R5 #4), so SSP is switched off whenever lhd
  closes its last hub node. If the vendor lhd closed every node during a normal run, the hub
  would restart there (bounded, logged). Expected: lhd keeps its nodes open while it runs (not
  verified on 6.12).
- R16: `ssp_bbd_session_retired()` waits for `comm_mutex`, which an SSP transfer holds while it
  waits for the hub's answer. Pending transfers are completed first, so the wait is normally
  short; at worst it is the transfer timeout (bounded, seconds), with the session mutex held.
  Since R6 a hub reset also holds `comm_mutex` for its side effects; that is short (no waits).
  Since R11, session cleanup also holds `s2_power_lock`. A concurrent `mcu_power` write therefore
  waits for the cleanup to finish, and a cleanup waits for at most one power operation: an ACPM
  write, two reads, the 20 ms settle and the link reset.
- R18: between a session change and the new session's first completed hub init, the hub counts
  as resetting (R6 #1), so the debug timer does not reset it. If the new session's init gives up
  after 4 failures, the flag is cleared as on 4.9. The debug timer may then retry with a reset,
  once its own stamps (fresh at the bump) are 7 s old, within the kernel's 3-reset limit.
- R19: the RX decoder resets (R7 audit, R8 S3). A ttyBCM open resets framing only. The link
  state resets when the hub restarts or the session changes, and the next reliable packet then
  sets the base.
  - Compared with 4.9: 4.9 never reset it, and so could misroute after a hub restart. R8 also
    accepts any first sequence number, where 4.9 accepted only 1 at boot.
  - Assumption: a restarted chip starts a fresh reliable sequence. This is not observed on
    hardware.
  - If the hub kept running across a link reset while a retransmission of its last reliable
    packet arrived first, that packet would be processed twice: one duplicate answer, which
    matches no pending request or repeats a sensor event. Link resets happen only around a real
    hub restart, so this needs a running hub at those points.
- R20: an aborted transfer (hub reset, session change, dropped answer) now returns -1 to its
  caller. 4.9 returned success with an unfilled buffer. Callers already handle transfer
  failures (timeouts). The difference is that they now see the failure instead of zeros.
- R17: the R5 ordering argument for retirement: a session is retired only when no thread of
  lhd's group still runs on the recorded `mm`, so no hub I/O of that execution can be in flight
  (exec waits for the other threads to exit first; a thread inside a syscall is not exiting).
  The final close is covered by the file counts (and, for `/sys/bbd`, the store hold). The
  ordering is reasoned from kernel semantics, not observed.
- R21: the teardown gate (R17). Removal and shutdown wait for every hub syscall or store in
  progress. None blocks on userspace; the longest is an SSP transfer timeout or a session cleanup
  (bounded, seconds). A deadlock would need a gated path that waits for something the teardown
  holds. The teardown holds only the gate (write) and the device lock, takes `misc_mtx` before
  the gate, removes no sysfs node, and waits only on works, timers and the PM notifier chain,
  none of which take the gate. A gated path must also never wait for a work while holding a
  lock that work takes: R18 fixed the one case (`enable_irq=0`), and the R18 audit covers the
  rest. This is reasoned and modelled, not observed: the trial never
  unbinds the driver. Lockdep would report any nesting of the gate.
- R12: if Android init restarts lhd while the old process still holds a hub node, the new one is
  refused until the old one has exited (`another process holds the hub nodes`). Bounded by lhd's
  restarts.
