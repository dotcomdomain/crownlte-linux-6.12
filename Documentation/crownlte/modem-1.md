# crownlte modem-1: the 4.9 modem_v1 driver on 6.12, stages M0 and M1

Branch `crownlte-modem-1` from int16 `74a0e0cbd`, worktree `/mnt/ssd/modem1` on gekko. Build only;
nothing here has run on the phone. The design is `roadmap/modem-design.md` (sha `1757f98f`, cited as
DESIGN), the 4.9 reference kernel is `/root/crownlte-hid-kernel` (K49), and the 4.9 boot log is
LOG49 = PC `C:\Users\Patrick\Downloads\Codex Projects\kernel-upgrade\research\diagnostic-capture\trial-kmsg-20261015\first-return\2-last_kmsg.bin`
(a NUL-padded kmsg dump; LOG49 line numbers are those of `tr -d '\000'` output).

Owner decisions applied (2026-11-17): D1 G-CP armed only in a separate M1 trial DTB; D2 the CP
firmware is the phone's own RADIO, copied into RAM at trial time; D3/D4 EFS is a read-only RAM copy
of the whole partition in M0-M1; D5 `IOCTL_MODEM_CP_UPLOAD` only logs, debug level stays LOW; D9 no
voice/ABOX work; D10 no KLAT and no CP RAM logging; D11 SIM slot 1.

**No daily DTB changes.** No daily DTB has a modem node, so the daily kernel never probes the
driver: `exynos9810-crownlte-int14` and every int16 trial DTB rebuild byte-identical.

## 1. Commits

| Repo | Commit | Subject |
|---|---|---|
| kernel | `1af7d0184` | soc: samsung: cal-if: CP_CTRL read through EL3, no PMUCAL table drift |
| kernel | `eb036598a` | misc: modem_v1, mcu_ipc: forward-port the 4.9 SS310AP modem interface |
| kernel | `8b92dcac8` | arm64: dts: exynos: crownlte: modem nodes and the M0/M1 trial DTBs |
| kernel | `9e56c5b06` | crownlte: modem host tests: gate state machine, SIPC5 framing, user ABI |
| kernel | (this file) | Documentation: crownlte: modem-1.md |
| rom-ram/src | `b364669` (branch `modem-m0m1`, worktree `/mnt/ssd/modem1-romram`, from build-41's `04d7074`) | romram: MODEM=m0\|m1, whole-EFS and RADIO read-only RAM copies |
| rom-ram/src | (next) | RUN-SHEET: modem M0 (unattended) and M1 |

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
  `-EPERM` with one line, `<node>: ioctl 0x<cmd> by <comm> refused: G-CP closed`.
- The mailbox stays disarmed: `mcu_ipc` refuses and counts every register write, and no mailbox,
  CP_FAIL or CP_WDT interrupt is requested.
- `misc_open`/`vnet_open` send no `INIT_END`, `write()` on the link returns `-EPERM`, and
  suspend/resume/shutdown never touch the CP.

**Armed:** the 4.9 protocol, with these rules:

| Request | Rule (both checked in `modem_gate.c`, host-tested) |
|---|---|
| `SECURITY_REQ` mode 0, 2 | allowed; the first one runs `cal_cp_init()` (as 4.9); **mode 0 first unmaps the BOOT window** and marks it secured whatever EL3 answers; a mode 2 that returns `CP_NO_ERROR` (0) releases it |
| `SECURITY_REQ` mode 1 (dump), 5 (RAM logging) | refused (D5, D10) |
| `XMIT_BOOT` mode 0 | allowed only while the BOOT window is not secured (maps it on demand) |
| `XMIT_BOOT` mode 1 (dump boot loader) | refused (D5) |
| `MODEM_ON`, `BOOT_ON`, `BOOT_OFF`, `DL_START` | need a CP powered in this boot (`cal_cp_init()` ran); 4.9 always issued them after `SECURITY_REQ`, and `AP2CP_CFG` (0x14820000) is unpowered before that |
| `MODEM_OFF`, shutdown, reboot | stop only a CP powered in this boot (4.9 asserted the CP reset unconditionally) |
| `DUMP_START`, `RAMDUMP_START`, `SHMEM/VSS/ACPM/CPLOG_FULL_DUMP` | refused in every state (debug level LOW never asks, D5) |
| `CP_UPLOAD` | log only, returns 0, no panic, in every state (D5) |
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
| logging | no payload bytes; CP boot log and CP_UPLOAD text sanitised | privacy (DESIGN 1.5, R7) |
| board revision | `androidboot.revision=` as 4.9, else DT `model_info-system_rev` ("028" → 28) | 6.12 trials have no `androidboot.revision` |
| mailbox | disarmed until G-CP; `GATE_MAILBOX_AP2CP` held (HWACG, so enable/disable are no-ops: it cannot be gated); the interrupt is wake-enabled | s2idle needs it to wake on CP traffic; deep sleep wakes through the PMU mask, as 4.9 |
| CP DVFS | CL0/CL1 `freq_qos` on policies 0/4 (ECT tables, as 4.9); MIF/INT `dev_pm_qos` on the int16 acpm-devfreq devices; **the MIF/INT tables written to the CP are 6.12's devfreq levels** (8 MIF levels, not ECT's 11; ECT stays the fallback) | 6.12 runs 8 MIF levels; a CP index must name a level the AP can deliver |
| sleep | CP wakelock = wakeup source; PDA_ACTIVE and kernel time sent to the CP at suspend/resume only for a CP powered in this boot; the existing `exynos9810-sleep` rule stays (deep refused while `CP_STAT` = 0, unless `samsung,sleep-with-cp-off`) | fits the arbiter: no new veto, no wake bit change |
| crash | a CP crash releases the CP wakelock and every CP DVFS floor | 4.9 kept both until the CP rebooted |
| GRO | only inside the link's own NAPI poll (per-CPU `mif_gro_napi`) | 4.9 used a Samsung `napi_get_current()` |
| reboot / power-off | `modem_shutdown()` in device shutdown, before the int16 G-POWEROFF sys-off handlers | no CP traffic cut mid-way |
| 4.9 bugs | `NUM_SIPC_MULTI_FRAME_IDS` was `(2 ^ 7)` = 5 (overran `sk_multi_q[]`); `free_mif_buff()` tested the cell unlocked and accepted the pool end; `kfree()` of devm memory; `BUG()` on a probe error; unchecked ECT level counts; the CP boot log printed without a terminator; a failed ZMB cell offset was written to the ring as an offset | all fixed |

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
| `CP_UPLOAD` panic | log only (D5) | all |
| NV writes through RFS | EFS read-only in M0-M1 (EROFS) | M7 |
| KLAT, CP RAM logging | not ported (D10) | - |
| call audio via ABOX VSS | not in this task (D9) | M3b |

## 7. Tests (`tools/testing/crownlte/modem-tests.sh`)

| Test | Result |
|---|---|
| `modem-gate-test.c` (the real `modem_gate.c`): table of every 4.9 boot0 ioctl × 6 gate states, the LOG49 boot sequence (first boot, silent reset, failed re-init, failed mode 0), M0 refusals, 5000 random sequences against an independent model, the sanitiser | **PASS 894,055 checks**; `modem-gate-mutants.sh` **20/20 caught** |
| `modem-framing-test.{c,sh}` (the real `sipc5.h`, `circ_queue.h`, `sipc5_build_config/header` extracted from `modem_io_device.c`): header round trip, padding, multi-frame id/more bit, ring write/read at every wrap, space/usage, start-byte and length checks | **PASS 204,242,098 checks**; **15/15 mutants caught** |
| `modem-abi-check.py`: ioctl numbers, `modem_state`, struct layouts compiled from both trees, the trial DTB `mif_pdata` node against the 4.9 DTB (297 properties), node names, sysfs names, `ds_detect` in the built object; **S1: no file/block-device/VFS call, no `panic()`, no payload printer in the driver (it cannot write EFS or RADIO)** | **PASS 689 checks**; `modem-abi-mutants.sh` **18/18 caught** (12 source, 6 DTB) |
| vehicle `modem-vehicle-check.py` (rom-ram): read-only opens, read-only loops, read-only mounts, RADIO only in M1 at 0440, TEE_T2 exclusion, fatal on failure; no EFS bytes in the M0/M1 ramdisks | **PASS 26 checks**; `modem-vehicle-mutants.sh` **12/12 caught** |

Build: `make O=/mnt/ssd/modem1-out ARCH=arm64 LLVM=-18`, config `crownlte-modem1.config`
(= `crownlte-int14.config` + `SEC_MODEM_SS310AP`, `MCU_IPC`, `SHM_IPC`; olddefconfig identical).
**W=1: 0 warnings** on every changed file: `drivers/misc/modem_v1/*`, `drivers/misc/mcu_ipc/*`,
`pmucal_cp.c`, `cal-if.c`. Image rc 0, 0 new warnings; a re-make compiles nothing.

## 8. DTBs, ramdisks, packs

| Artifact | sha256 |
|---|---|
| Image (9e56c5b06) | `24348132d7eebabd97aee8e6c5ebf6be4ee652103ab84e69b52afcbad085949e` |
| config `crownlte-modem1.config` | `290b95f7c5ef3afba0f88d3c240d2cb51e6cc72eb25d07ddecb2e345f718f06b` |
| DTB `romram-v23a-modem-m0` (int16 trial base + `modem.dtsi` + `modem-m0.dtsi`) | `f34638795c0665e4d5f08ba0ce31b15dfd443ea91a74259a06f320af12616116` |
| DTB `romram-v23a-modem-m1` (int16 trial base + `modem.dtsi` + `modem-m1.dtsi`, G-CP) | `6cb7a364433c9dd6f2bfe35a53c076c02814c62f683addbc884a026228b08788` |
| ramdisk build-61 (MODEM=m0) | `18cf1901733d26a919313411c4a2c1e1ca01d22d8e61caa0f6f5948912a2c8a1` |
| ramdisk build-62 (MODEM=m1) | `fd49e31b82aa675fe0aea347db7a14833f47ba1aef21d5ffa9b2c2bad4d53c63` |
| pack `modem-m0` recovery.img | `5ea23b8f0c2664271833dbb702437a4817c92b4928feaf3b8d5c81921a54a67e` |
| pack `modem-m1` recovery.img (**do not run until M0 passed and Sol approved M1**) | `b21775225c5a6ae9327cbc7cf4b814e0dc6d1035dc6496b67412518be4bdb51c` |

- The M0 and M1 DTBs differ only in the gate flag and `/model`.
- Ramdisks: rom-ram `modem-m0m1` `b364669`, built with build-41's settings (`DEADLINE=600 ADB=1
  ADB_ROOT=1 EFS_RO_DIR=a5 SHUB_S2=1 AUDIO_A5=1`) plus `MODEM`. With `MODEM` unset, the same source
  rebuilds build-41 byte-identical (`9c899d79`).
- Packs: shim `bbea9590`, parent `a8198be0`, restore RECOVERY `8763860c`, 68,149,248 bytes.
- PC copies are in `C:\Users\Patrick\tools\trial-romram-20261104\modem-m0\` and `modem-m1\`, each
  with `PROVENANCE.txt` and `SHA256SUMS`, verified on the PC. modem-m1 also has a
  `DO-NOT-RUN-...txt` marker.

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
  are not packed.

## 9. PASS criteria, line by line against LOG49

The kernel lines below are from this port (`mif:` prefix as 4.9); LOG49 references show the 4.9
equivalent where one exists.

### M0 (read-only discovery; G-CP closed; no RADIO in the vehicle)

| # | Expected on 6.12 (M0) | LOG49 / 4.9 | PASS rule |
|---|---|---|---|
| 1 | `shm_ipc ... modem_if reserved: paddr=0xf0000000 size=0x9200000` | 4.9 probe (before LOG49's window) | present |
| 2 | `CP memory map: no MEM table (cold boot), DT sizes` or `CP memory map verification: PASS!` + `table_id_ver`; then `paddr=0xF0000000, total_size=0x09200000, ipc_off=0x08000000, ipc_size=0x00500000, cp_size=0x07900000, vss_size=0x00700000` and `zmb_off=0x08500000, zmb_size=0x00B00000` | DESIGN 1.3 (open question 1) | sizes equal; the variant recorded |
| 3 | `mcu_ipc: mcu_ipc_cp: mcu_ipc probe done (disarmed, clock held, irq N not requested yet)` | 4.9 armed at probe | present |
| 4 | `mif: ss310ap_init_modemctl_device: G-CP closed: CP_FAIL/CP_WDT and the mailbox stay unrequested (M0 read-only discovery)` | 4.9 requested them | present |
| 5 | `discovery (read only): G-CP closed (M0), ds_detect 1, board_rev 28, CP memory map table ...` | LOG49:703 (`model_info-system_rev: 028`), :1226 (`sys_rev:28`) | board_rev 28 |
| 6 | `discovery: PMU+0x0038 CP_STAT = 0x00000001`, `PMU+0x0504 RESET_SEQUENCER_STATUS = 0x00000000`, 0x280/0x284/0x1320-0x1338 values | LOG49:946 (`RESET_SEQUENCER_STATUS = 0x00000000` before init); `suspend-s0.md:238` (CP_STAT 0x1) | CP_STAT 0x1, status 0x0 |
| 7 | `discovery: CP_CTRL_NS (SMC READ_CTRL) = 0x........ status 0`, same for `CP_CTRL_S` | LOG49:950,952 (the 4.9 values after init: 0x002016a2 / 0x00000008) | status 0 (EL3 answers); no SError |
| 8 | `discovery: cal_cp_status (...) = 0`, `GICD 0x10101238 = ... (bit 28 0)` | LOG49:946,954 (bit 28 set only after init) | status 0 |
| 9 | `mcu_ipc ... snapshot: MCUCTLR ... INTMSR0 ...`, 8 `ISSRxx..yy` lines; `discovery: mailbox writes refused so far: 0` | 4.9 reached the mailbox at probe | readable, no hang, 0 refused |
| 10 | `mif: modem_probe: mif_sipc5: --- G-CP closed, read-only discovery (M0)` | - | present |
| 11 | vehicle: `modem: EFS RAM copy on read-only loopN, ext4 ro,noload at /mnt/vendor/efs: bytes=20971520 sha256=<h>` | - | present; `<h>` equal on two runs |
| 12 | vehicle: `modem: efs-ro list: 24 files match the whole-EFS copy (sha ok)` | - | present (a mismatch line is a finding, not a FAIL) |
| 13 | `modem-check[boot]`: mount `loopN ext4 ro,...`, `ok write ... refused`, `factory.prop`/`nv_data.bin present`, `by-name/RADIO: absent`, `ds_detect=2 simslotcount=2`, `modem_state=OFFLINE`, all 11 nodes, `rmnet: 8 interfaces`, `PASS` | LOG49:1225 (`Dual SIM detect = 2`) | PASS line; `ds_detect=2` (factory.prop from the copy) |
| 14 | `modem-m0-probe: ... PASS 41` (11 nodes, 8 rmnet, rmnet0 type 519, the sysfs paths, STATUS 0 before and after, 8 refused ioctls with EPERM, the boot0 write with EPERM, CP_UPLOAD 0) and in kmsg `IOCTL_MODEM_CP_UPLOAD by modem-m0-probe: log only, no panic (D5): CP Crash M0 probe: D5 log-only check.` | 4.9 would panic | PASS; the phone keeps running |
| 15 | one `refused: G-CP closed` line per refused ioctl (from the probe, rild, any cbd attempt) | - | present; no `SECURITY_REQ ... mode=0/2` line, no `CP first Init!`, no `PMUCAL: smc_write` |
| 16 | cbd: `partition path : .../by-name/RADIO` and an open failure; init restarts it (as every int16 trial without a driver) | LOG49:924-932 (TOC lines need RADIO: they move to M1) | cbd reaches no boot ioctl |
| 17 | rild: `umts_ipc0 opened, no INIT_END (G-CP closed)` lines | LOG49:1567 (INIT_END) | no INIT_END |
| 18 | no SError, no `Unable to handle`, no `mcu_ipc ... not armed: write ... refused` except from the probe's refused paths | - | none, or only from the paths listed |
| 19 | `modem-check[late]` 300 s later: same as #13 | - | PASS |

M0 FAIL: any CP power-on line (`CP first Init!`, `PMUCAL: smc_write`, `AP2CP_CFG`), any SError, a
probe FAIL, a CP_UPLOAD panic, or EFS not the read-only loop copy.

Deviation from DESIGN M0: the owner restricted RADIO to M1. cbd therefore cannot read the TOC in M0,
and the TOC comparison (LOG49:924-932) moves to M1 #2. The probe exercises the refusal paths cbd
would have hit.

### M1 (G-CP armed; RADIO and EFS read-only RAM copies)

| # | Expected on 6.12 (M1) | LOG49 | PASS rule |
|---|---|---|---|
| 1 | discovery lines as M0 #5-#9, then `mcu_ipc: ... armed (G-CP): writes allowed, irq N, wakeup` and `--- G-CP ARMED (trial DTB)` | - | present |
| 2 | cbd `toc[1].name = BOOT ... size=0x00001e40`, `MAIN ... m_off=0x40010000 size=0x02410ec0`, `VSS ... size=0x0055ce10`, `NV ... size=0x00100000` | LOG49:924-927 | identical names/offsets/sizes (same firmware) |
| 3 | `shmem_ioctl: get srinfo:umts_boot0, size = 4092` | LOG49:935 | present |
| 4 | `shmem_security_request: mode=2, size=0x0, addr=0x0, cp_base_addr=0xf0000000`; `PMUCAL: raw_read RESET_SEQUENCER_STATUS = 0x00000000`; `CP first Init!`; `smc_write CP_CTRL_NS = 0x002016a2`; `smc_write CP_CTRL_S = 0x00000008`; `RESET_SEQUENCER_STATUS = 0x00000005`; `INTERRUPT_SET_PENDING = 0x10000000`; `return_value=0x0000000b(CP_NOT_WORKING)` | LOG49:943-955 | identical values |
| 5 | four `xmit_bin` stages BOOT/MAIN/VSS/NV (m_off 0, 0x10000, 0x7900000, 0x4900000) with no refusal | LOG49:959,961,1110,1135 | all four |
| 6 | `BOOT window unmapped before the secure-boot SMC`, `mode=0, size=0x1e40, addr=0x2410ec0`, `return_value=0x00000000(CP_NO_ERROR)` within 1 s | LOG49:1141-1162 (130 ms) | CP_NO_ERROR (open question 3: EL3 without the TEE daemon) |
| 7 | `IOCTL_MODEM_ON`, `Dual SIM detect = 2`, `sys_rev:28, ds_det:1 (0x4700)`, `__raw_readl(AP2CP_CFG): 0x00000000` then `0x00000001`, `CP_CPU will work right now!!!` | LOG49:1221-1229 | identical |
| 8 | `IOCTL_MODEM_BOOT_ON`, `state changed (OFFLINE -> BOOTING)`, `cp_status=1` | LOG49:1275-1280 | identical |
| 9 | `IOCTL_MODEM_DL_START`; cbd `OK!! resp 0xA00D == exp`, `OK!! resp 0xAF00 == exp` | LOG49:1283-1293 | both |
| 10 | `IOCTL_MODEM_BOOT_OFF`, `smc_write CP_CTRL_NS = 0x002016a2` (4.9 printed 0xc02016a2 here: the table drift, section 4) | LOG49:1295-1299 | value printed without drift |
| 11 | `INIT_START <- ss360ap`, `PIF_INIT_DONE -> ss360ap`, `CP_START <- ss360ap`, `state changed (BOOTING -> ONLINE)` within 15 s of BOOT_OFF | LOG49:1418-1472 (1.1 s) | ONLINE |
| 12 | `Clear CP boot log`, cbd `Boot up process done!!!` | LOG49:1478,1500 | present |
| 13 | rild: `write_clk_table_to_shmem`: `TABLE_COUNT[1]: 14`, `[2]: 21`, `MIF: CP table = 6.12 devfreq levels (8) instead of ECT (11)`, `TABLE_COUNT[3]: 8`, INT count as 6.12; `umts_ipc1->INIT_END->ss360ap`; `umts_ipc0`, `umts_rfs0` opened | LOG49:1505-1580 (MIF 11) | MIF 8; INIT_END sent |
| 14 | 10 min after ONLINE: no `CP_FAIL`, `CP_WDOG`, `CRASH_*`, SError or abort; `modem_state` ONLINE in `modem-check[late]`; mailbox IRQ count sane (`/proc/interrupts`) | - | stable |
| 15 | vehicle: `modem: RADIO RAM copy on read-only loopN ... bytes=<n> sha256=<h>` (same `<h>` on every M1 run) and `modem-check`: `by-name/RADIO: block node 7:N mode 440 root:radio ... ro=1` | - | present |
| 16 | EFS untouched: `modem-check` write refused; no `nv not exist`, `create default NV`, `create_empty_nv`, `Def Nv restored`, `Nv restored`, `NvBackup rebuilt`, `IMEI_CERT_FAIL`, `EFS filesystem error` in logcat/kmsg (`NvBackup backup failed` / EROFS from rild are expected) | DESIGN 3.1 | none of the forbidden strings |
| 17 | at the return reboot: `ss310ap_shutdown: +++` ... `---` before the reboot | 4.9 `modem_shutdown` | present |

## 10. Open questions

1. The `use_cp_memory_map` variant after a warm reboot from 4.9 (M0 #2 records it; DESIGN probe
   P49-1, deferred by D7). With the MEM table, mode 0 gets `mode | phys_base`, as 4.9.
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

## 11. Run sheet

ROM-RAM `RUN-SHEET.md` section "modem: M0 (unattended) and M1" (rom-ram/src branch `modem-m0m1`).
