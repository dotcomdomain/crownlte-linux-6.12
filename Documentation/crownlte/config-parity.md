# crownlte 4.9 -> 6.12 kernel config parity

Date: 2026-11-19 (fix round 1 the same day). Build-only work; the phone was not used by this branch.
Runtime facts marked *(owner phone, read-only)* were read from the owner's 4.9 phone by the
coordinating agent on 2026-11-19 and are quoted, not re-measured here.

Branch `crownlte-config-parity` on int16 `e98ad47f0`. Scope: PARITY-GAPS.md items P2 (USB host
classes), P3 (containers/root, kernel config part), P4 (security) and P5 (suspend sync). P1
(multimedia) is out of scope. Sections 7-9 map the GPT Sol 6.2 reviews (R1: S1-S10; R2: S11-S14; R3: S15-S21) to the changes.

## 1. Method

- 4.9: `/proc/config.gz` from the owner's phone (4.9.337, D0 2026-11-19, `config-4.9.gz`).
- 6.12: the int16 build `.config` (`/mnt/ssd/int16-out/.config`, md5 `920376940eb5...`), which is
  `arch/arm64/configs/crownlte-int14.config` at `e98ad47f0` after olddefconfig (identical).
- Every option that is `=y` or `=m` in 4.9 and not `=y` in 6.12 was listed, including symbols that are
  absent from the 6.12 `.config`. Each absent symbol was looked up in the Kconfig files of both trees
  (6.12: this tree; 4.9: `/root/crownlte-hid-kernel`) to tell "defined in 6.12 but dependencies unmet"
  from "does not exist in 6.12", and to find where 4.9 defined it (Samsung driver directories).
- Reference for P3: this tree's `arch/arm64/configs/gki_defconfig` (android16-6.12).
- Scope limit: options that are off in **both** kernels (for example `NTFS_FS`/`NTFS3_FS`) are not
  in the 837; section 4.5 lists the ones that matter for daily use.

Result: **837** options.

| 6.12 state | Count |
|---|---|
| explicitly off (`# ... is not set`) | 157 |
| absent, defined in 6.12 (dependencies unmet) | 119 |
| absent, not defined in 6.12 | 561 |

## 2. What this branch changes

One config commit (plus the fix-round-1 config commit):
- `arch/arm64/configs/crownlte_parity.fragment` (new): the requested options, commented (136 `=y`
  lines, one `is not set` line).
- `arch/arm64/configs/crownlte-int14.config` (the config the int16 build uses) regenerated from its
  `e98ad47f0` version:

      git show e98ad47f0:arch/arm64/configs/crownlte-int14.config > base.config
      ARCH=arm64 LLVM=-18 scripts/kconfig/merge_config.sh -m -O $O \
          base.config arch/arm64/configs/crownlte_parity.fragment
      make O=$O ARCH=arm64 LLVM=-18 olddefconfig
      cp $O/.config arch/arm64/configs/crownlte-int14.config

Policy as in `crownlte_android.fragment`: built-in only (`MODULES` stays off), and no option binds an
Exynos 9810 block. Every driver added is a USB/HID class driver, a protocol, or a core framework.

**Every fragment line landed** in the final `.config` (each `=y` line found verbatim; the one
`is not set` line, `HW_RANDOM_EXYNOS`, is off). No Kconfig dependency dropped any of them.

### 2.1 Enabled

| Item | Options (fragment) | Pulled in by Kconfig |
|---|---|---|
| P2 USB audio | `SND_USB_AUDIO` | `SND_HWDEP`, `SND_RAWMIDI` |
| P2 USB serial/modem/printer | `USB_ACM`, `USB_WDM`, `USB_PRINTER` | |
| P2 USB Ethernet | `USB_USBNET`, `USB_RTL8150`, `USB_RTL8152`, `USB_NET_AX8817X`, `USB_NET_AX88179_178A`, `USB_NET_CDCETHER`, `USB_NET_CDC_EEM`, `USB_NET_CDC_NCM`, `USB_NET_CDC_MBIM`, `USB_NET_NET1080`, `USB_NET_CDC_SUBSET(_ENABLE)`, `USB_BELKIN`, `USB_ARMLINUX`, `USB_NET_ZAURUS` (all as 4.9) | `MII`, `PHYLIB`, `PHYLINK`, `MDIO_BUS`, `FIXED_PHY`, `SWPHY`, `OF_MDIO`, `FWNODE_MDIO`, `AX88796B_PHY`, `USB_RTL8153_ECM`, `NET_SELFTESTS`, `PHYLIB_LEDS` (no PHY drivers for SoC MACs; no DT mdio node exists) |
| P2 MIDI gadget | `USB_CONFIGFS_F_MIDI` | `USB_F_MIDI` |
| P2 LED core (for HID/gamepad LEDs) | `NEW_LEDS`, `LEDS_CLASS`, `LEDS_CLASS_MULTICOLOR`, `LEDS_TRIGGERS`, `INPUT_LEDS` | `RFKILL_LEDS`. Every LED *hardware* driver and every optional trigger stays off |
| P2 gamepads, FF, tablets | `INPUT_FF_MEMLESS`, `INPUT_JOYSTICK`, `JOYSTICK_XPAD(_FF,_LEDS)`, `TABLET_USB_{ACECAD,AIPTEK,HANWANG,KBTAB}` | all other joystick drivers off |
| P2 HID drivers | the 61 `HID_*` / `*_FF` options 4.9 had (section 6, "enabled"), plus GKI's `HID_PLAYSTATION` + `PLAYSTATION_FF` (DualSense), `HID_STEAM`, `HID_PLANTRONICS`, `HID_BATTERY_STRENGTH`, `NINTENDO_FF` | |
| P3 IPC, cgroups, XDP | `SYSVIPC`, `CGROUP_DEVICE`, `CGROUP_NET_PRIO`, `XDP_SOCKETS`, `XDP_SOCKETS_DIAG` | `SYSVIPC_SYSCTL`, `SYSVIPC_COMPAT` |
| P3 iptables | `IP6_NF_NAT`, `IP6_NF_TARGET_MASQUERADE`, `NETFILTER_XT_MATCH_{ADDRTYPE,CONNLABEL,RECENT,SCTP}`, `NF_CONNTRACK_LABELS`, `IP_NF_MATCH_AH` | |
| P3 ipset | `IP_SET`, `IP_SET_HASH_IP`, `IP_SET_HASH_NET`, `NETFILTER_XT_SET` (the 4.9 set types) | `IP_SET_MAX=256` |
| P3 nftables | `NF_TABLES`, `NF_TABLES_{INET,IPV4,IPV6,BRIDGE}`, `NFT_{CT,LIMIT,LOG,MASQ,NAT,REDIR,REJECT,COMPAT}` (the 4.9 set; the 4.9 `NFT_COUNTER/META/EXTHDR/SET_*/CHAIN_*` are core in 6.12) | `NFT_REJECT_{INET,IPV4,IPV6}`, `NETFILTER_FAMILY_BRIDGE` |
| P4 | `DM_CRYPT` (+ `CRYPTO_TWOFISH`, as 4.9), `INET6_AH`, `HW_RANDOM` (core only) | `CRYPTO_ESSIV`, `XFRM_AH`, `HW_RANDOM_ARM_SMCCC_TRNG` (cannot bind here, 4.4) |
| other parity | `DNOTIFY` (fcntl `F_NOTIFY` API), `ZRAM_BACKEND_LZO` (4.9 zram could use lzo; lz4/zstd were already on) | |

**GKI android16-6.12 check (P3).** GKI enables `CGROUP_NET_PRIO`, `XDP_SOCKETS`, `DM_CRYPT`,
`HW_RANDOM`, `SND_USB_AUDIO`, the USB net drivers (as modules) and the HID set above. It does **not**
enable `NF_TABLES`, `IP_SET`, `IP6_NF_NAT`, `BRIDGE_NETFILTER`, `SYSVIPC` or `CGROUP_DEVICE`. The
ones enabled here are kernel prerequisites the 4.9 kernel provides; that the owner's workloads run
on 6.12 with them is a runtime question (section 5), not something the config proves.

### 2.2 Considered and not enabled (fix round 1)

| Option | 4.9 | Decision | Why |
|---|---|---|---|
| `SUSPEND_SKIP_SYNC` | y | off (`sync_on_suspend` = 1, the 6.12 default) | durability on a writable daily kernel (4.2, S1) |
| `BRIDGE_NETFILTER` | y | off, available on demand | owner's container uses host networking; per-netns cost before any bridge (4.3, S3) |
| `NF_LOG_IPV4` | y | not needed | only selects `NF_LOG_SYSLOG`, already on in int16 (S4) |
| `NF_CONNTRACK_BRIDGE` | n | off | bridge `ct` only for a demonstrated workload (4.3, S4) |

### 2.3 Investigated, left off (open)

| Option | Why left off | What it would take |
|---|---|---|
| `RANDOMIZE_BASE` | No seed source on this platform (section 3) | a seed path first |
| `SLUB_CPU_PARTIAL` | Efficiency: default `y` in mainline, GKI and 4.9; off in int16 with no recorded reason. It changes SLUB per-CPU caching (faster alloc/free, a little more memory) | a measured efficiency trial; then one line |
| `ARM64_VA_BITS_39` | 4.9 and GKI use 39-bit VA (3-level page tables); int16 uses 48 (4-level: one more level per TLB-miss walk, more page-table memory) | changes the kernel VA layout: an efficiency-track decision with a measured trial |
| `BPF_LSM` | BPF-LSM programs need BTF (`DEBUG_INFO_BTF` + pahole): a large build and Image change; no known consumer on the phone | BTF build first |
| `ECRYPT_FS` | Lineage 23 uses FBE (fscrypt); no known consumer | one line if a consumer appears |
| `GPIO_SYSFS` | deprecated sysfs GPIO ABI; no known consumer | one line |

## 3. KASLR (`RANDOMIZE_BASE`) investigation

**Recommendation: leave it off for now.** Turning it on would build a relocatable-at-runtime kernel
that never randomizes, on both the trial path and a future sboot BOOT image, because nothing hands
the kernel a seed. Two different things share the name "KASLR" on this phone and are kept apart
below: sboot's *physical placement and reservation* (`kaslr_region=`), and Linux *virtual* KASLR
(the image offset from a seed). Tags: [C] confirmed from code or binary, [I] inferred.

**4.9.**
- [C] Config: `RANDOMIZE_BASE=y`, `RELOCATABLE=y`; Samsung's `RELOCATABLE_KERNEL` (sboot passes
  PHYS_OFFSET/TEXT_OFFSET in x1/x2 and the kernel relocates itself) is **not set**.
- [C] Virtual KASLR seed: only `/chosen/kaslr-seed` (`arch/arm64/kernel/kaslr.c:28-44`
  `get_kaslr_seed()`, which zeroes the property in place after reading it); with seed 0,
  `kaslr_early_init()` returns 0 (`kaslr.c:100-105`) and the image stays at `KIMAGE_VADDR`.
- [C] `kaslr_region=` **is** consumed (correction of the first version of this document, whose grep
  was truncated): `arch/arm64/mm/init.c:569-590` (`__setup("kaslr_region=")`, built with
  `RELOCATABLE=y`) parses `size@base` and `memblock_reserve()`s it. It does not feed the virtual
  offset.

**sboot** (N960FXXU9FVG2, `watchdog-research/sdb-analysis.elf`, sha256 09d0dd96...):
- [C] No `kaslr-seed` or `rng-seed` string anywhere. The `/chosen` properties it writes are
  `bootargs`, `linux,initrd-start` and `linux,initrd-end`.
- [C] It fetches a random number from the crypto manager over SMC (`[CM] get random number`,
  `KASLR failed to get random number %x` at 0x13ab48) and emits a ` kaslr_region=0x%x@0x%x` bootarg
  (format at 0x13a4d0, referenced at 0x8d92c). The trial DTs and the daily int14 DTB (decoded:
  `sboot-kaslr@80001000 { reg = <0x00 0x80001000 0x1000>; no-map; }`) reserve that page. What sboot
  stores there and how the random number is used is not reverse-engineered.
- [I] So 4.9's virtual KASLR most likely never randomizes on this phone.

**4.9 baseline checks (read-only, no `kptr_restrict` change; fix round 2, S12).**
- Seed: `ls /proc/device-tree/chosen/`. A seeded boot leaves a `kaslr-seed` property (zeroed in
  place); no property means no seed was passed. *Pending (phone read).*
- Physical reservation: `cat /proc/cmdline` for the `kaslr_region=` value, compared with the DT
  reservation `0x1000@0x80001000`. *Pending (phone read).*
- Virtual offset: **INCONCLUSIVE.** [C] The running kernel's source (`8665533d`) prints the
  "Virtual kernel memory layout" `.text` line with `%p`, which this 4.9 tree hashes
  (`lib/vsprintf.c:1580-1588` `ptr_to_id()`, `(ptrval)` before the key is ready). The build-matched
  last_kmsg on gekko (`/mnt/ssd/sleep2/ref-last_kmsg.bin`, `4.9.337-ies-g8665533db42e`) indeed shows
  `.text : 0x (ptrval)`; it has no "Kernel Offset:" panic line (`setup.c:386-395` notifier) and no
  command line. `research/diagnostic-capture/` on the PC has no "Kernel Offset:" line either.
  `/proc/kallsyms` shows zeros at Android's `kptr_restrict=2`, and `/proc/iomem` gives physical
  addresses only. A future build-matched 4.9 panic log ("Kernel Offset: disabled" or
  `0x... from 0x...`) would settle it.
- (These were acceptance item A13 in fix round 1; they belong to the 4.9 baseline, not to 6.12.)

**6.12.**
- [C] Seed sources (`arch/arm64/kernel/pi/kaslr_early.c:23-54`): `/chosen/kaslr-seed`, else `RNDR`
  if the CPU has FEAT_RNG. Cortex-A55 and Exynos M3 (Armv8.2) have no FEAT_RNG. `RELOCATABLE=y` is
  already set.
- [C] 6.12 has no `kaslr_region=` handler. The sboot page is protected only by the DT reservation,
  which the daily DTB carries. **A future native BOOT image must keep `sboot-kaslr@80001000` (or an
  equivalent reservation matching sboot's `kaslr_region=` value) in its DT.**
- [C] Trial path (ROM-in-RAM RECOVERY): the uniLoader shim copies the Image to 0x92000000 and enters
  it with its own embedded DTB (`/chosen/bootargs = "panic=30 ro ..."`, no `kaslr-seed`), x1-x3 = 0.
  sboot's FDT and bootargs are not passed on. A future BOOT image booted by sboot directly would get
  sboot's FDT, which has no `kaslr-seed` either.
- [C] KPTI is already on under 6.12 (trial log: "CPU features: detected: Kernel page table isolation
  (KPTI)"), so a seeded KASLR (`kaslr_requires_kpti()`: no E0PD here) would add no KPTI cost.

**Fixed-VA dependencies: none found.**
- [C] crownlte 6.12 code: no hard-coded kernel virtual address (`0xffff8000...`/`0xffffff80...`) in
  any C/H/S/DTS file the port changed. The only image-address uses are `__pa_symbol(cpu_resume)` in
  `exynos9810-pm.c`, `exynos9810-sleep.c` and `cpuidle-exynos9810.c`, which follow KASLR.
- [C] Trial tooling (`int16-tools`, `int14-tools/romram-src`, the packers): no kallsyms or System.map
  address use; `RUN-SHEET.md` uses System.map only to check that symbols exist. The pstore/serial
  captures are text.

**Seed options, if KASLR is wanted.** No cheap, verified seed source exists for the current boot
paths.
1. A loader stage with a verified entropy source writes a fresh `/chosen/kaslr-seed` before kernel
   entry (the shim for trials; for a native BOOT, the only pre-kernel code is sboot itself). The
   standard source would be the SMCCC TRNG, but this firmware's support for it is unknown: the DT
   uses PSCI 0.1 function IDs, so 6.12 never even discovers the SMCCC version (4.4). The CM SMC sboot
   uses and the contents of the `sboot-kaslr` page are other candidates; both need RE first, and any
   new SMC needs a TEE-track review.
2. Then: `RANDOMIZE_BASE=y`, check the boot log for the randomized offset, re-check the pstore and
   ramoops paths, and keep `nokaslr` on the trial command line as a fallback.

## 4. Risk notes

### 4.1 Boot memory and image size

Build: `make O=/mnt/ssd/cfgpar-out ARCH=arm64 LLVM=-18` (as int16), rc 0. 73 warnings, all vendor
bcmdhd and identical to int16's base build; no new warning. A re-make compiles nothing. All 31 kbuild
DTBs (each with its `.dtb.cmd`) are byte-identical to int16's, and the daily DTB from `build-dtb.sh` is `40b0a1432365ae9a...`
(integration-16.md section 10): the config does not touch DT.

| | int16 `e98ad47f0` | this branch (fix round 1) | delta |
|---|---|---|---|
| Image | 33,677,320 | 35,725,320 | +2,048,000 (+6.1 %) |
| Image.gz | 11,817,083 | 12,642,562 | +825,479 |
| header `image_size` (with BSS) | 35,258,368 | 37,289,984 (0x02390000) | +2,031,616 |
| Image sha256 | `403df590acbff8f9...` (int16-out) | `3d8b6d861946253c811dddd020f0f974cdc06cd65ac8d4b8678df8fb6497ee41` | |

The first version of the branch (`6fa7e0ca9`) built Image `c943cc30566e928d...`, the same size: the
three options removed in fix round 1 did not cross a section alignment boundary.

- **Fixed-address clearance (trial path).** The shim copies the Image to 0x92000000. The header
  `image_size` 0x02390000 puts its end at 0x94390000 (exclusive). The next fixed reservation above it
  in the decoded int14 and sleepu-r12 DTBs is 0xa0000000: 0x0bc70000 = 197,591,040 bytes (188.44 MiB) between them. The DT
  also has a dynamically placed 192 MiB reusable CMA pool (`size = <0xc000000>`, `alloc-ranges`
  0x80000000-0xffffffff), which memblock places outside the kernel image. The loader at 0x87000000
  must end below 0x92000000 (packer check, `pack-rom-ram.py:74`).
- **Packing estimate (RECOVERY).** The int16-sleepu-r12 pack header gives an unpadded body of
  34,510,864 bytes (loader with embedded Image 34,198,592, DT 307,200); with this Image it becomes
  about 36,558,864 bytes, against the 68,149,248-byte partition image. The first parity pack must still
  pass the packer's own overlap and size checks (`pack-rom-ram.py:74,95-101`). A native BOOT layout
  is not checked here.
- **Runtime memory.** About 2 MB more kernel text/data. At init (not only on use): ipset allocates
  its set-pointer table per network namespace (`IP_SET_MAX` 256 x 8 B = 2 KiB,
  `ip_set_core.c:2370-2386`); nftables initializes per-net and global state
  (`nf_tables_api.c:11826-11876`); the hwrng core allocates its two buffers; the LED selection also
  registers RFKill LED triggers (`net/rfkill/core.c:204-217,1434`) besides input LEDs. No new
  unconditional periodic polling was found in these paths. Idle residency and power are unmeasured.

### 4.2 Suspend: sync stays on (S1)

- 4.9 skips the global filesystem sync before suspend (`SUSPEND_SKIP_SYNC=y`). The daily 6.12
  config keeps the 6.12 default: `sync_on_suspend_enabled = !IS_ENABLED(CONFIG_SUSPEND_SKIP_SYNC)`
  (`kernel/power/main.c:288`), so `/sys/power/sync_on_suspend` reads `1`.
- What the knob does (`kernel/power/suspend.c:642-654`): with `1`, `enter_state()` runs
  `pm_sleep_fs_sync()` before the freezer, and that sync is abortable by a wakeup event. With `0`,
  neither happens. Explicit `fsync()` and device PM are unaffected either way.
- Why `1` on a writable daily kernel: writeback does **not** pause cleanly for sleep (`bdi_wq` is not
  a freezable workqueue, `mm/backing-dev.c:493-501`; the first version of this document said
  otherwise), and `vm.dirty_expire_centisecs` is only the age at which data becomes eligible for
  writeback, not a bound on loss. Without the sync, dirty data can sit in RAM for the whole sleep. The
  global sync is also what requests an f2fs checkpoint (`fs/f2fs/super.c:1803-1823`) or waits for an
  ext4 journal commit (`fs/ext4/super.c:6324-6360`). FBE does not change these rules. sd's suspend
  flush (SYNCHRONIZE CACHE) is conditional and only flushes the device cache; it cannot write dirty
  page-cache pages (`drivers/scsi/sd.c:4209-4241`, `drivers/ufs/core/ufshcd.c:3076-3101`).
- Today 6.12 runs UFS read-only and the guard completes matching flushes locally
  (integration-16.md section 11), so skipping the sync would add no persistence risk *now*. The
  writable path must forward real flushes again, including explicit filesystem flushes
  (`ufs-write-plan.md`).
- `checkpoint=disable` (planned for the first rw /data boots, W5) is neither a durability mode nor a
  complete rollback (fix rounds 2-3, S11/S15/S18; details and sources in `ufs-write-plan.md` W5, R1):
  - Entering it may GC and sync, then commits a `CP_PAUSE` checkpoint (`fs/f2fs/super.c:2391`); that
    checkpoint, taken at the 6.12 mount, is the rollback point.
  - Unpinned, already-checkpointed blocks are always written out of place in this mode
    (`need_inplace_update()` asks `f2fs_should_update_outplace()` first, `data.c:2889-2936`), so
    ordinary files, cold-extension files included, return to the `CP_PAUSE` state after a crash.
  - Pinned files are the exception and are overwritten in place (`data.c:2873-2886`); their new
    contents can persist through a rollback.
  - `fsync()` gives no normal durability guarantee: it returns after the data write without a flush
    or a checkpoint (`file.c:300-309,402-404`, `super.c:1803-1823`). After a crash ordinary data
    rolls back, pinned in-place data can remain.
  - W5 is therefore a requirements list (R1-R6 in `ufs-write-plan.md`) whose design must be completed
    and reviewed before any USERDATA write: read-only pin inventory (D-PIN), control of writers
    outside the f2fs rollback, and a disposable-media rehearsal through the real 4.9 recovery path.
- Trials may write `0` to `/sys/power/sync_on_suspend` at runtime to measure. A faster default is
  reconsidered only after writable-suspend measurements with normal mount options (suspend latency,
  power, sudden-loss recovery). Unverified today: writable suspend, sudden-loss recovery, latency and
  power savings.

### 4.3 Netfilter, cgroups and sockets next to Android (S3, S4, S5)

Owner phone facts *(owner phone, read-only, 4.9)*: `iptables` is v1.8.11 (legacy); there is no nft
userspace binary; the droidspaces container "t3" uses `net_mode=host` (no bridge) and a sparse image
on a loop device (`BLK_DEV_LOOP=y` in both kernels); Tailscale runs (`tailscaled`, `tailscale0` on
`/dev/net/tun`); interfaces include `rndis0`, `swlan0` (hotspot) and `p2p0`.

- netd programs the legacy xtables and eBPF (cgroup skb, tc). Nothing here changes those; every
  xtables option netd needs was already on. Android's legacy rules must be preserved.
- nftables: a bare nft table installs no packet hook. A table with a hooked base chain is a second,
  independent firewall: it can drop traffic that netd's rules accepted, and for NAT the first rule
  that initializes a mapping wins (`nf_tables_api.c:381`, `nf_nat_core.c:938-957`). With no nft
  binary on the phone and the container in host mode, nothing creates nft tables today. If a
  container userland brings `iptables-nft`, record which backend it uses and validate host and NAT
  modes together with Tailscale, hotspot (`swlan0`) and IPv6.
- `NF_TABLES_BRIDGE` gives stateless bridge-family rules only. Native bridge conntrack needs
  `NF_CONNTRACK_BRIDGE`, which stays off; without modules a bridge `ct` expression fails with
  `-EPROTO` (`nft_ct.c:507`, `nf_conntrack_proto.c:483-492,590-599`). Enable it only for a
  demonstrated workload.
- `BRIDGE_NETFILTER` is **off** (fix round 1). When built in, br_netfilter keeps per-netns state, a
  sysctl table and a netdev notifier from boot; on the first bridge in a network namespace it
  installs its hooks and keeps them until that namespace is torn down. IPv4, IPv6 and ARP calls into
  netfilter default on, and per-bridge options can enable them independently
  (`br_netfilter_hooks.c:526-539,764,1117-1140,1252-1259,1311-1319`). A host-side bridge would then
  push bridged packets through Android's forwarding policy. The owner's container uses host
  networking, so it is not needed; it is one line if a bridged container is wanted, and then blanket
  `bridge-nf-call-*` sysctl changes should be avoided (they could disable filtering a container
  expects).
- cgroups: `CGROUP_BPF` already provided the cgroup-v2 device-policy hook. `CGROUP_DEVICE` adds the
  v1 `devices` controller **and** an extra permission check on device-node operations
  (`security/device_cgroup.c:815-870`), even when its default policy allows. `CGROUP_NET_PRIO` adds a
  transmit-path check that returns early when no priority map is set (`net/core/dev.c:4017-4039,4472`).
  4.9 mounts v1 `blkio`, `cpu` (`/dev/cpuctl`), `cpuset`, `schedtune` (`/dev/stune`), `freezer` and
  cgroup2 at `/sys/fs/cgroup` *(owner phone)*; neither `devices` nor `net_prio` is mounted there.
- `SYSVIPC` adds the IPC syscalls and per-IPC-namespace state; it does not change cgroup-v2 policy.
  `/proc/sysvipc/{msg,sem,shm}` exist on 4.9 *(owner phone)*.
- `XDP_SOCKETS` registers the AF_XDP family, per-net state and a netdev notifier
  (`net/xdp/xsk.c:1696-1707,1747-1796`). It attaches nothing to any interface and does not speed up
  Tailscale's TUN by itself. Zero-copy support on the phone's interfaces is unverified.
- AOSP's android-base config has historically listed `SYSVIPC` as must-be-off (VTS kernel-config
  test). The 4.9 daily kernel has `SYSVIPC=y` and `IP6_NF_NAT=y` with Lineage 23 and boots normally.

### 4.4 Other side effects reviewed

- **SMCCC TRNG (S8 and owner item).** `HW_RANDOM_ARM_SMCCC_TRNG=y` came with `HW_RANDOM`
  (`ARM_SMCCC_TRNG` itself is not a symbol in this tree). It binds only to the `smccc_trng` platform
  device, which `smccc_devices_init()` registers only if `smccc_trng_available`
  (`drivers/firmware/smccc/smccc.c:74-78`). That flag is set only by `arm_smccc_version_init()`,
  whose only caller is `psci_init_smccc()` from `psci_probe()` (`drivers/firmware/psci/psci.c:619,673`),
  and `psci_probe()` runs for PSCI 0.2/1.0 only. The crownlte DTs use `compatible = "arm,psci"` with
  function IDs (PSCI 0.1), and every 6.12 trial log shows `psci: Using PSCI v0.1 Function IDs from DT`
  (e.g. `trial-romram-20261104/sleep3/kmsg-serial.txt`). So on this platform the kernel never
  probes the SMCCC version or the TRNG, the device is never registered, the driver never binds, and
  no TRNG SMC is issued (the first version of this document wrongly said a probe SMC already ran).
  Whether the firmware implements the SMCCC TRNG is unknown (4.9 predates it; no trial log has a
  `smccc`/`trng` line). **First trial must observe:** no `smccc_trng` in dmesg, no
  `/sys/bus/platform/devices/smccc_trng`, and `/sys/class/misc/hw_random/rng_current` = `none`. A
  DT matching PSCI 0.2+ (`arm,psci-0.2`/`arm,psci-1.0`) would enter `psci_probe()`; the SMCCC
  discovery branch there additionally needs the firmware to report PSCI >= 1.0
  (`psci.c:655-681`). Such a DT change needs this re-reviewed (fix round 2, S14).
- `HW_RANDOM_EXYNOS` (5250/850 TRNG) is set off explicitly, as the other generic Exynos drivers.
- The 9810 TRNG: 4.9 used `HW_RANDOM_EXYNOS_SWD` + `EXYRNG_USE_CRYPTOMANAGER`, an SMC interface
  to the secure-world crypto manager. Not ported (secure-world interface; PARITY-GAPS P4). Porting it
  would mean a small hwrng driver issuing the 4.9 SMC sequence, a TEE-track review of that SMC, and a
  trial. Until then `/dev/hwrng` exists without a device (reads fail); the kernel CRNG is unaffected.
- HID drivers apply to Bluetooth HID too (Android's Bluetooth stack feeds HID through `uhid`; `UHID`
  and `USB_HID` are both built in), so they matter as soon as Bluetooth works, not only with OTG
  host. Controller LEDs need no optional timer/heartbeat trigger.
- `USB_CONFIGFS_F_MIDI` is a gadget function; it still needs the Android USB gadget configuration
  ("midi" function) and an enumeration check (section 5). All other P2 drivers are host-side and
  stay idle until OTG host (G-OTG) works.
- LED class: `/sys/class/leds` appears and holds only LEDs registered by input/HID devices. The
  phone's own notification LED is still unported (integration-15.md, owner decision).
- **schedtune.** 4.9 mounts the Samsung/Android `schedtune` controller at `/dev/stune` *(owner
  phone)*, and the vendor `cgroups.json` declares it without `"Optional": true`
  (`rom-ram/testroot/vendor/etc/cgroups.json`; `task_profiles.json` uses `schedtune.boost` and
  `schedtune.prefer_idle`). Upstream 6.12 has no schedtune, but **this tree does**:
  `CGROUP_SCHEDTUNE=y` in int16, a private compat controller (`kernel/sched/stune_compat.c`,
  `8819c221c`). Every 6.12 ROM-in-RAM trial logs `schedtune: real legacy groups with SPC and
  wake-up preference adapter`, and the trial logcat checked (`bt-hal-r2-efs/logcat-all.txt`) has no
  schedtune setup failure. Runtime acceptance item: section 5 (A6).

### 4.5 Removable storage (S7)

- Built in (unchanged by this branch): `VFAT_FS`, `EXFAT_FS`, `NLS_UTF8`, `USB_STORAGE`, `USB_UAS`
  (int16 config lines 5549, 5553, 5678, 3950, 3965). Upstream exFAT replaces Samsung's sdFAT for the
  filesystem format. sdFAT also exposed a virtual SELinux xattr and vendor uevents
  (`SDFAT_VIRTUAL_XATTR`, `SDFAT_UEVENT`, 4.9 `fs/sdfat/Kconfig`); upstream exFAT has neither, so
  labeling relies on Android's mount context.
- Expected: FAT and exFAT on SD (behind G-SD) and USB OTG storage (behind G-OTG) mount through vold.
  No SD card or OTG storage is in use today *(owner phone)*.
- `NTFS3_FS`/`NTFS_FS` are off in both kernels: an optional gap if the owner ever needs NTFS media.
- Unverified: actual vold mounting, labeling and app access (section 5).

## 5. Daily-use acceptance (runtime checks, S10; executable form, fix rounds 2-3: S13, S19-S21)

The config shows only that the kernel prerequisites exist (for example `POSIX_MQUEUE`, already on in
int16, and `BLK_DEV_LOOP`). Each check below has its own boot mode, fixture, procedure, pass and
fail condition. None has been run.

**Boot modes.**
- **RR** = ROM-in-RAM RECOVERY trial of the parity Image (current trial path; storage read-only,
  /data not the owner's; PID1's `crownlte_diag` gadget owns the only UDC).
- **DB** = 6.12 daily BOOT, Magisk-patched, with the owner's /data writable. Needs a 6.12 BOOT image
  and a completed W5 (`ufs-write-plan.md`); until both exist every DB case is **BLOCKED (W5)**.
- **49** = the owner's running 4.9 (read-only baseline capture, no changes).

**Status words.** READY (can run on the named fixture now), PENDING FIXTURE (runnable once the named
tool exists), BLOCKED (gate named), SKIPPED (precondition absent, recorded, not a failure), INVALID
(the run did not create its precondition; rerun).

**Suspend evidence** (A4, A11): a real deep sleep is shown by the `exynos9810-sleep` driver's
`deep cycle:` line (platform outcome and `%llu ms` asleep) with outcome *slept*, not by a changed
`/sys/power/wakeup_count` or `PM: suspend exit` alone (both also appear for aborted or s2idle
cycles).

**Baselines to capture first on 49 (read-only, no setup changes by the capture itself):**
`iptables-save`/`ip6tables-save` of `filter`, `nat`, `mangle`, `raw` in whatever tethering state
the phone is in at capture time (the state recorded), counters stripped; `/proc/<pid>/cgroup` and
`/dev/stune/{top-app,foreground,background}/schedtune.{boost,prefer_idle}` for a foreground and a
backgrounded app; container `t3`'s netns, cgroup mode and device policy (A3); `/sys/block/zram0/
{comp_algorithm,disksize,mm_stat}`; the owner's accessory list with each one's 4.9 behaviour (A7);
the top-15 apps by foreground time (`dumpsys usagestats`) as the A5 app set.

| ID | Mode | Fixture | Procedure | Pass | Fail | Status |
|---|---|---|---|---|---|---|
| A1 Magisk | DB | Magisk 30.7 app; the parity BOOT image | Patch the image in the Magisk app, flash, boot; `su -c id` | boots to Lineage; app shows Magisk installed; `uid=0` | patch error, boot loop (AshLooper trips), or `su` denied | BLOCKED (W5, BOOT image) |
| A2 Zygisk | DB | injector **Zygisk Next** (`zygisksu`, ptrace-based, `zygiskd64`); Zygisk module **zygisk_vector** (Xposed-compatible framework) on top; a test app in Vector's scope with a trivial hook module | Boot; check Zygisk Next status (its action/WebUI); open Vector manager; launch the test app | Zygisk Next reports zygote64 injected; Vector reports the framework active; the test app shows the hook's effect | injection not reported, Vector inactive, zygote crash/restart loop, or the hook absent | BLOCKED (W5) |
| A3 Container | DB | droidspaces container `t3`, `net_mode=host`, sparse image on a loop device; the 49 baseline of its netns, cgroup mode and device policy | Start `t3`. (a) `readlink /proc/1/ns/net` vs `readlink /proc/<t3 init pid>/ns/net`. (b) Inside: `curl -sI https://deb.debian.org/` and `ping -c 3 <named tailnet peer IP>`. (c) `ipcmk -Q`, `ipcs -q`, `ipcrm -q <id>`. (d) Device nodes: read 1 byte from `/dev/null`, `/dev/zero`, `/dev/urandom` (expected allowed) and from **`/dev/block/sda`** (UFS LUN0 whole disk), after confirming with `ls -l` that the node exists in the container; expected result = the one recorded on 49 (if the policy denies it: `EPERM`/`EACCES` or node absent; if the policy allows it, another node from the policy's deny list is named and used instead). (e) Record the cgroup mode: `cat /proc/<t3 init pid>/cgroup` and `stat -f -c %T /sys/fs/cgroup` inside | (a) equal IDs; (b) an HTTP status line and 3 replies; (c) queue created, listed, removed; (d) allow/deny and errno exactly as on 49; (e) same cgroup mode as on 49 | any difference from these | BLOCKED (W5) |
| A4 Tailscale | DB | `tailscaled` running, `tailscale0` up; one named peer | Screen off, no USB host attached; wait until a `deep cycle:` line shows outcome *slept* with >= 300000 ms asleep; wake; start `tailscale ping -c 1 <peer>` immediately | pong within 60 s of the resume, without touching Tailscale | no qualifying `deep cycle:` within 20 min (INVALID, rerun), or no pong within 60 s, `tailscale0` gone, or a manual reconnect needed (FAIL) | BLOCKED (W5) |
| A5 zram | DB | `big_zram_4gb` module (zram0 4 GiB, zstd); the A5 app set from 49 | Check `comp_algorithm` shows `[zstd]`, `disksize` 4294967296, swap on. Pressure: open the 15 apps in sequence, then inside `t3` hold 3 GiB of touched, non-uniform pages for 2 min: each 4 KiB page = 2 KiB from a seeded PRNG (seed 1) + its page index + zero fill (so no page is same-filled; zram counts those separately, `zram_drv.c:2560-2566`). Read `/sys/block/zram0/mm_stat` and `/proc/meminfo` before and after | swap used (SwapTotal - SwapFree) grows by >= 1 GiB; ratio (orig_data_size - same_pages x 4096) / compr_data_size (mm_stat fields 1, 2, 6) >= 2.0; no zram/zsmalloc warning or error; no kill of `system_server`, the launcher or the foreground app | swap growth < 1 GiB: INVALID (insufficient pressure, rerun with more); otherwise FAIL on any zram/zsmalloc warning, allocation failure, swap disabled, OOM of a persistent process, watchdog/reset, or ratio < 2.0 | BLOCKED (W5) |
| A6 schedtune | RR, then DB | vendor `task_profiles.json` profiles **MaxPerformance** (JoinCgroup schedtune `top-app`), **HighEnergySaving** (JoinCgroup `background`), **CpuPolicySpread** (SetAttribute `STunePreferIdle`=1); a test binary that calls `SetTaskProfiles(tid, {...})` (libprocessgroup) on a known spinning test task | Apply MaxPerformance; read `/proc/<tid>/cgroup` and `/dev/stune/top-app/tasks`. Apply HighEnergySaving; same reads for `background`. Apply CpuPolicySpread to the task (in its current group); read that group's `schedtune.prefer_idle`; restore the original value. `logcat -d` for libprocessgroup | `/dev/stune` mounted with the vendor groups (incl. `bg_abnormal`, `bg_cached`); the tid appears in `top-app`, then in `background`; `prefer_idle` reads 1 after CpuPolicySpread; `schedtune.boost` values equal the 49 baseline; no libprocessgroup/task-profile errors | missing mount or group, tid not moved, attribute not written, values differ from 49, or profile errors | PENDING FIXTURE (RR: the test binary); BLOCKED (DB repeat, W5) |
| A7 USB accessories | DB | the owner's actual accessory list with each one's 4.9 behaviour (49 baseline; e.g. USB-C audio adapter/DAC, gamepad, keyboard/mouse, USB Ethernet); one FAT32 and one exFAT OTG stick with known labels | Plug each and use it as on 49 (audio playback through the Android USB audio route; gamepad input + rumble in a tester; typing/pointing; Ethernet DHCP + browsing); OTG sticks: vold mount, label shown, a file read and written from an app | each behaves as recorded on 49 | no enumeration, a function missing compared with 49, or a kernel warning on plug/unplug | BLOCKED (G-OTG, W5) |
| A7b SD card | DB | one FAT32 and one exFAT SD card with known labels | Insert each; vold mount, label in Settings/Files, read and write a file from an app | both mount with the right label; files readable and writable by apps | no mount, wrong label, permission errors | BLOCKED (G-SD, W5) |
| A8 Bluetooth HID | DB | the owner's BT gamepad and keyboard | Pair; use: gamepad buttons/sticks in a tester, rumble if supported; typing | input works (not just binding): every control registers, rumble works where the device has it | pairing works but input missing or wrong, or no rumble | BLOCKED (Bluetooth bring-up, W5) |
| A9 MIDI gadget | gadget-capable fixture (DB, or a dedicated RR gadget test) | USB cable to a Linux PC (`amidi -l`, `lsusb -v`) | Select "MIDI" in the USB preferences (or, in a dedicated RR test, assign the UDC to g1 explicitly); check the `midi` function is linked into the active config (`/config/usb_gadget/g1/configs/b.1/`) and `UDC` is set; on the host list the device | the function is linked and bound; the host enumerates a USB MIDI interface and `amidi -l` lists a port | function not linked, bind error, or not enumerated | BLOCKED: on RR, PID1 owns the only UDC and g1 cannot bind (integration-14.md, USB scope); needs DB (W5) or the dedicated RR gadget test |
| A10a Rule capture | 49, then DB | read-only dumps only | First record which tables exist (`cat /proc/net/ip_tables_names /proc/net/ip6_tables_names`, `nft list tables`): a named dump such as `ip6tables -t nat -S` can instantiate a table that did not exist and register its hooks (`ip6_tables.c:979`, `x_tables.c:1271`, `ip6table_nat.c:108`), so dump only tables listed there and record the others as absent. Dump the existing tables for IPv4 and IPv6 in the tethering state the phone is in (state recorded); normalize: strip counters, map dynamic interface names (`rndis0`/`ncm*`, `swlan*`, `tun*`/`tailscale0`) and addresses (DHCP leases, /64 prefixes) to placeholders; diff with the 49 dump of the same state | identical after normalization, except deltas listed beforehand as documented 6.12 differences | any undocumented delta | BLOCKED (W5) |
| A10b Traffic | DB | container `t3` running; a hotspot client; a USB-tethered PC; Tailscale peer | Enable hotspot and USB tethering; client and PC each fetch an HTTPS URL; IPv6: `ping -6` from the phone and from a client to an IPv6 host; `tailscale ping` to the peer; then repeat A10a for the tethering-on state | all fetches and pings succeed | any failure; IPv6 unavailable on the network: that sub-case is SKIPPED (recorded) | BLOCKED (W5) |
| A10c nft/ipset smoke | DB | inside a throwaway network namespace (`ip netns add t`), using the container's `nft`/`ipset` userland | `nft add table inet t`, a **base** chain hooked on the ping path (`nft add chain inet t out { type filter hook output priority 0 \; }`) with a counter rule (a regular chain has no hook and its counter can stay 0 on a working kernel), `ping` over a veth pair, read the counter; `ipset create s hash:ip`, `ipset add s <ip>`, an `iptables -m set` rule in that netns, ping, read its counter; delete the netns | counters increment; nothing changes in the host netns (A10a dump unchanged) | errors (`EPROTO`, `ENOENT`), no increment, or a host-netns rule change | BLOCKED (W5) |
| A11a Suspend, read-only | RR | current sleep trial setup (int16-sleepu style) | Check `/sys/power/sync_on_suspend` = 1; run N >= 10 suspend/resume cycles | every cycle has a `deep cycle:` *slept* outcome and resumes; whenever a flush is issued, the guard's `diagnostic completes SCSI opcode 35 locally with GOOD` count rises (integration-16.md section 11) | a failed suspend step, DATA_PROTECT on a flush, a cycle without a resume within the trial's alarm + 2 s, or a hang | READY (RR) |
| A11b Suspend, writable | disposable writable fixture (never the owner's /data) | f2fs with checkpoints enabled and explicit options: the vendor set without `checkpoint=disable`, tested once with `fsync_mode=posix` and once with the vendor `fsync_mode=nobarrier` (which suppresses the non-atomic fsync flush even with checkpoints on, `file.c:402`) | Write a checksummed canary and `fsync()` it; suspend (qualifying `deep cycle:`); force a controlled reset during sleep (watchdog or a timed reset); reboot | `fsck.f2fs` clean before any repair; the canary verifies with `posix`; the `nobarrier` result recorded; latency and power with `sync_on_suspend` 1 and runtime 0 recorded | fsck errors, canary missing or corrupt under `posix` | BLOCKED (writable fixture; W5 design) |
| A12 hwrng | RR | parity Image; kprobe events (`KPROBE_EVENTS=y`) | dmesg: `psci: Using PSCI v0.1 Function IDs from DT` and no `PSCIv%d.%d detected in firmware` line (so `psci_probe()` and SMCCC discovery never ran); `ls /sys/bus/platform/devices/`; `cat /sys/class/misc/hw_random/rng_current`; runtime: kprobes on `smccc_trng_probe` and `smccc_trng_read`, then read `/dev/hwrng` once | the PSCI 0.1 line present and no `PSCIv` line; no `smccc_trng` device; `rng_current` = `none`; the read fails; zero kprobe hits | an `smccc_trng` device, a `PSCIv` detection line, or any kprobe hit (TRNG SMCs are issued only from those paths and from the arch RNG, which needs `smccc_trng_available`) | READY (RR) |

The former A13 (4.9 KASLR evidence) is part of the 4.9 baseline in section 3.

## 6. Classification of all 837 options

Classes: **enabled** (real gap, closed here); **renamed/replaced** (the 6.12 equivalent is named);
**intentionally off** (citation); **open** (real gap left off, section 2.3); **debug**
(instrumentation, not a user feature); **P1 multimedia**; **obsolete/n.a.** (removed upstream or
from Android, other architecture/SoC, build-only, or selected automatically);
**Samsung-only/hardware track** (out-of-tree Samsung driver; the track that owns it).

The machine-readable list (symbol, 4.9 value, int16 state, class, note) is generated by
`classify.py` from `gap-raw.tsv` (both in `/mnt/ssd/cfgpar-tools/` on gekko); fix round 1 moved
`SUSPEND_SKIP_SYNC` and `BRIDGE_NETFILTER` to intentionally off, `NF_LOG_IPV4`, `ASHMEM` and
`SCHED_TUNE` to renamed/replaced, and the AOA audio gadget to obsolete.

| Class | Count |
|---|---|
| enabled | 143 |
| renamed/replaced | 96 |
| intentionally off | 44 |
| open (left off) | 6 |
| debug | 24 |
| P1 multimedia | 21 |
| obsolete/n.a. | 136 |
| Samsung-only/hardware track | 367 |
| **total** | **837** |

### enabled (143)

| Symbol | 4.9 | int16 | Note |
|---|---|---|---|
| `CGROUP_DEVICE` | y | off | P3 |
| `CGROUP_NET_PRIO` | y | off | P3 |
| `CRYPTO_TWOFISH` | y | off | P4 (dm-crypt cipher parity) |
| `CRYPTO_TWOFISH_COMMON` | y | absent (deps unmet) | P4 (dm-crypt cipher parity) |
| `DM_CRYPT` | y | off | P4 |
| `DNOTIFY` | y | off | parity: fcntl(F_NOTIFY) userspace API |
| `DRAGONRISE_FF` | y | absent (deps unmet) | P2 |
| `FIXED_PHY` | y | absent (deps unmet) | P2 |
| `GREENASIA_FF` | y | absent (deps unmet) | P2 |
| `HID_A4TECH` | y | off | P2 |
| `HID_ACRUX` | y | off | P2 |
| `HID_ACRUX_FF` | y | absent (deps unmet) | P2 |
| `HID_APPLE` | y | absent (deps unmet) | P2 |
| `HID_BELKIN` | y | off | P2 |
| `HID_CHERRY` | y | off | P2 |
| `HID_CHICONY` | y | off | P2 |
| `HID_CYPRESS` | y | off | P2 |
| `HID_DRAGONRISE` | y | off | P2 |
| `HID_ELECOM` | y | off | P2 |
| `HID_EMS_FF` | y | off | P2 |
| `HID_EZKEY` | y | off | P2 |
| `HID_GREENASIA` | y | off | P2 |
| `HID_GYRATION` | y | off | P2 |
| `HID_HOLTEK` | y | off | P2 |
| `HID_KENSINGTON` | y | off | P2 |
| `HID_KEYTOUCH` | y | off | P2 |
| `HID_KYE` | y | off | P2 |
| `HID_LCPOWER` | y | off | P2 |
| `HID_LOGITECH` | y | absent (deps unmet) | P2 |
| `HID_LOGITECH_DJ` | y | absent (deps unmet) | P2 |
| `HID_LOGITECH_HIDPP` | y | absent (deps unmet) | P2 |
| `HID_MAGICMOUSE` | y | off | P2 |
| `HID_MICROSOFT` | y | off | P2 |
| `HID_MONTEREY` | y | off | P2 |
| `HID_MULTITOUCH` | y | off | P2 |
| `HID_NINTENDO` | y | absent (deps unmet) | P2 |
| `HID_NTRIG` | y | off | P2 |
| `HID_ORTEK` | y | off | P2 |
| `HID_PANTHERLORD` | y | off | P2 |
| `HID_PETALYNX` | y | off | P2 |
| `HID_PICOLCD` | y | off | P2 |
| `HID_PRIMAX` | y | off | P2 |
| `HID_PRODIKEYS` | y | off | P2 |
| `HID_ROCCAT` | y | off | P2 |
| `HID_SAITEK` | y | off | P2 |
| `HID_SAMSUNG` | y | off | P2 |
| `HID_SMARTJOYPLUS` | y | off | P2 |
| `HID_SONY` | y | absent (deps unmet) | P2 |
| `HID_SPEEDLINK` | y | off | P2 |
| `HID_SUNPLUS` | y | off | P2 |
| `HID_THRUSTMASTER` | y | off | P2 |
| `HID_TIVO` | y | off | P2 |
| `HID_TOPSEED` | y | off | P2 |
| `HID_TWINHAN` | y | off | P2 |
| `HID_UCLOGIC` | y | off | P2 |
| `HID_WACOM` | y | off | P2 |
| `HID_WALTOP` | y | off | P2 |
| `HID_WIIMOTE` | y | absent (deps unmet) | P2 |
| `HID_ZEROPLUS` | y | off | P2 |
| `HID_ZYDACRON` | y | off | P2 |
| `HW_RANDOM` | y | off | P4 |
| `INET6_AH` | y | off | P4 |
| `INPUT_FF_MEMLESS` | y | off | P2 |
| `INPUT_JOYSTICK` | y | off | P2 |
| `INPUT_LEDS` | y | absent (deps unmet) | P2 |
| `IP6_NF_NAT` | y | off | P3 |
| `IP6_NF_TARGET_MASQUERADE` | y | absent (deps unmet) | P3 |
| `IP_NF_MATCH_AH` | y | off | P3 |
| `IP_SET` | y | off | P3 |
| `IP_SET_HASH_IP` | y | absent (deps unmet) | P3 |
| `IP_SET_HASH_NET` | y | absent (deps unmet) | P3 |
| `JOYSTICK_XPAD` | y | absent (deps unmet) | P2 |
| `JOYSTICK_XPAD_FF` | y | absent (deps unmet) | P2 |
| `JOYSTICK_XPAD_LEDS` | y | absent (deps unmet) | P2 |
| `LEDS_CLASS` | y | absent (deps unmet) | P2 |
| `LEDS_TRIGGERS` | y | absent (deps unmet) | P2 |
| `LOGIG940_FF` | y | absent (deps unmet) | P2 |
| `LOGIRUMBLEPAD2_FF` | y | absent (deps unmet) | P2 |
| `LOGITECH_FF` | y | absent (deps unmet) | P2 |
| `LOGIWHEELS_FF` | y | absent (deps unmet) | P2 |
| `MII` | y | absent (deps unmet) | P2 |
| `NETFILTER_XT_MATCH_ADDRTYPE` | y | off | P3 |
| `NETFILTER_XT_MATCH_CONNLABEL` | y | off | P3 |
| `NETFILTER_XT_MATCH_RECENT` | y | off | P3 |
| `NETFILTER_XT_MATCH_SCTP` | y | off | P3 |
| `NETFILTER_XT_SET` | y | absent (deps unmet) | P3 |
| `NEW_LEDS` | y | off | P2 |
| `NFT_COMPAT` | y | absent (deps unmet) | P3 |
| `NFT_CT` | y | absent (deps unmet) | P3 |
| `NFT_LIMIT` | y | absent (deps unmet) | P3 |
| `NFT_LOG` | y | absent (deps unmet) | P3 |
| `NFT_MASQ` | y | absent (deps unmet) | P3 |
| `NFT_NAT` | y | absent (deps unmet) | P3 |
| `NFT_REDIR` | y | absent (deps unmet) | P3 |
| `NFT_REJECT` | y | absent (deps unmet) | P3 |
| `NFT_REJECT_INET` | y | absent (deps unmet) | P3 |
| `NFT_REJECT_IPV4` | y | absent (deps unmet) | P3 |
| `NFT_REJECT_IPV6` | y | absent (deps unmet) | P3 |
| `NF_CONNTRACK_LABELS` | y | off | P3 |
| `NF_TABLES` | y | off | P3 |
| `NF_TABLES_BRIDGE` | y | absent (deps unmet) | P3 |
| `NF_TABLES_INET` | y | absent (deps unmet) | P3 |
| `NF_TABLES_IPV4` | y | absent (deps unmet) | P3 |
| `NF_TABLES_IPV6` | y | absent (deps unmet) | P3 |
| `OF_MDIO` | y | absent (deps unmet) | P2 |
| `PANTHERLORD_FF` | y | absent (deps unmet) | P2 |
| `PHYLIB` | y | off | P2 |
| `RFKILL_LEDS` | y | absent (deps unmet) | P2 |
| `SMARTJOYPLUS_FF` | y | absent (deps unmet) | P2 |
| `SND_HWDEP` | y | absent (deps unmet) | P2 |
| `SND_RAWMIDI` | y | absent (deps unmet) | P2 |
| `SND_USB_AUDIO` | y | off | P2 |
| `SONY_FF` | y | absent (deps unmet) | P2 |
| `SWPHY` | y | absent (deps unmet) | P2 |
| `SYSVIPC` | y | off | P3 |
| `SYSVIPC_COMPAT` | y | absent (deps unmet) | P3 |
| `SYSVIPC_SYSCTL` | y | absent (deps unmet) | P3 |
| `TABLET_USB_ACECAD` | y | off | P2 |
| `TABLET_USB_AIPTEK` | y | off | P2 |
| `TABLET_USB_HANWANG` | y | off | P2 |
| `TABLET_USB_KBTAB` | y | off | P2 |
| `USB_ACM` | y | off | P2 |
| `USB_ARMLINUX` | y | absent (deps unmet) | P2 |
| `USB_BELKIN` | y | absent (deps unmet) | P2 |
| `USB_CONFIGFS_F_MIDI` | y | off | P2 |
| `USB_F_MIDI` | y | absent (deps unmet) | P2 |
| `USB_NET_AX88179_178A` | y | absent (deps unmet) | P2 |
| `USB_NET_AX8817X` | y | absent (deps unmet) | P2 |
| `USB_NET_CDCETHER` | y | absent (deps unmet) | P2 |
| `USB_NET_CDC_EEM` | y | absent (deps unmet) | P2 |
| `USB_NET_CDC_MBIM` | y | absent (deps unmet) | P2 |
| `USB_NET_CDC_NCM` | y | absent (deps unmet) | P2 |
| `USB_NET_CDC_SUBSET` | y | absent (deps unmet) | P2 |
| `USB_NET_CDC_SUBSET_ENABLE` | y | absent (deps unmet) | P2 |
| `USB_NET_NET1080` | y | absent (deps unmet) | P2 |
| `USB_NET_ZAURUS` | y | absent (deps unmet) | P2 |
| `USB_PRINTER` | y | off | P2 |
| `USB_RTL8150` | y | off | P2 |
| `USB_RTL8152` | y | off | P2 |
| `USB_USBNET` | y | off | P2 |
| `USB_WDM` | y | off | P2 |
| `XDP_SOCKETS` | y | off | P3 |
| `XDP_SOCKETS_DIAG` | y | absent (deps unmet) | P3 |

### renamed/replaced (96)

| Reason / replacement | Symbols |
|---|---|
| replaced by the crownlte 6.12 drivers (EXYNOS_ACPM, ACPM cpufreq/devfreq, cpuidle-exynos9810, S2MPS18/S2DOS05) | `ARCH_EXYNOS9`, `ARM64_EXYNOS_CPUIDLE`, `ARM_EXYNOS9810_BUS_DEVFREQ`, `ARM_EXYNOS_ACME`, `ARM_EXYNOS_DEVFREQ`, `ARM_EXYNOS_UFC`, `DEVFREQ_GOV_SIMPLE_INTERACTIVE`, `DTS_9810_CROWN`, `EXYNOS9810_ACPM`, `EXYNOS_ACPM_MFD`, `EXYNOS_ACPM_S2D`, `REGULATOR_S2DOS05`, `SOC_EXYNOS9810_EVT1` |
| merged into NF_CONNTRACK / NF_NAT / NF_NAT_MASQUERADE / NF_LOG_SYSLOG (on) | `NF_CONNTRACK_IPV4`, `NF_CONNTRACK_IPV6`, `NF_LOG_COMMON`, `NF_NAT_IPV4`, `NF_NAT_IPV6`, `NF_NAT_MASQUERADE_IPV4`, `NF_NAT_MASQUERADE_IPV6`, `NF_NAT_NEEDED`, `NF_NAT_PROTO_DCCP`, `NF_NAT_PROTO_GRE`, `NF_NAT_PROTO_SCTP`, `NF_NAT_PROTO_UDPLITE` |
| merged into NF_TABLES core / NFT_NAT / NFT_MASQ / NFT_REDIR (enabled here) | `NFT_CHAIN_NAT_IPV4`, `NFT_CHAIN_NAT_IPV6`, `NFT_CHAIN_ROUTE_IPV4`, `NFT_COUNTER`, `NFT_EXTHDR`, `NFT_MASQ_IPV4`, `NFT_MASQ_IPV6`, `NFT_META`, `NFT_REDIR_IPV4`, `NFT_REDIR_IPV6`, `NFT_SET_HASH`, `NFT_SET_RBTREE` |
| Android gadget: ANDROID_USB_CONFIGFS_UEVENT / ANDROID_USB_CONFIGFS_F_ACC (on); MTP/PTP run in userspace over FunctionFS | `USB_CONFIGFS_F_ACC`, `USB_CONFIGFS_F_MTP`, `USB_CONFIGFS_F_PTP`, `USB_CONFIGFS_UEVENT`, `USB_F_ACC`, `USB_F_MTP`, `USB_F_PTP`, `USB_G_ANDROID` |
| S7: Samsung sdFAT replaced by upstream EXFAT_FS + VFAT_FS (on); sdFAT virtual SELinux xattr and vendor uevents not provided (config-parity.md 4.5) | `SDFAT_ALIGNED_MPAGE_WRITE`, `SDFAT_DELAYED_META_DIRTY`, `SDFAT_FS`, `SDFAT_STATISTICS`, `SDFAT_SUPPORT_STLOG`, `SDFAT_UEVENT`, `SDFAT_USE_FOR_EXFAT`, `SDFAT_VIRTUAL_XATTR` |
| ION replaced by DMA-BUF heaps (DMABUF_HEAPS_SYSTEM/CMA on; libion_exynos prefers /dev/dma_heap) | `HPA`, `ION`, `ION_EXYNOS`, `ION_EXYNOS_STAT_LOG`, `ION_RBIN_HEAP`, `RBIN` |
| Samsung EMS replaced by upstream EAS + uclamp (the schedtune cgroup ABI is CGROUP_SCHEDTUNE) | `DEFAULT_USE_ENERGY_AWARE`, `FREQVAR_TUNE`, `PELT_UTIL_HALFLIFE_16`, `SCHED_EMS`, `SCHED_USE_FLUID_RT`, `SIMPLIFIED_ENERGY_MODEL` |
| IPsec modes are built into XFRM since 5.2 | `INET6_XFRM_MODE_BEET`, `INET6_XFRM_MODE_TRANSPORT`, `INET6_XFRM_MODE_TUNNEL`, `INET_XFRM_MODE_TRANSPORT`, `INET_XFRM_MODE_TUNNEL` |
| legacy I/O schedulers removed in 5.0; blk-mq schedulers are used | `CFQ_GROUP_IOSCHED`, `DEFAULT_CFQ`, `IOSCHED_CFQ`, `IOSCHED_NOOP` |
| replaced by MFD_S2MPS18_ACPM / RTC_DRV_S2MPS18_ACPM (PMIC over ACPM) | `MFD_S2MPS18`, `MFD_SEC_CORE`, `REGULATOR_S2MPS18`, `RTC_DRV_S2MPS18` |
| fscrypt replaced per-fs encryption: FS_ENCRYPTION (on) | `EXT4_ENCRYPTION`, `EXT4_FS_ENCRYPTION`, `F2FS_FS_ENCRYPTION` |
| replaced by the hardware watchdog S3C2410_WATCHDOG (guarded 9810 variant) | `HAVE_S3C2410_WATCHDOG`, `S3C2410_SHUTDOWN_REBOOT`, `SOFT_WATCHDOG` |
| renamed: CC_STACKPROTECTOR* -> STACKPROTECTOR* (on) | `CC_STACKPROTECTOR`, `CC_STACKPROTECTOR_STRONG` |
| Android wakelocks: PM_WAKELOCKS (on) | `WAKELOCK` |
| EROFS uses the generic LZ4 decompressor | `EROFS_FS_ARMV8_ACCELERATED_LZ4` |
| NO_HZ is a compat alias; NO_HZ_IDLE is on | `NO_HZ` |
| S4: NF_LOG_IPV4 only selects NF_LOG_SYSLOG, which int16 already has | `NF_LOG_IPV4` |
| S6: replaced by ASHMEM_C (on): /dev/ashmem with the ashmem ioctl ABI, C driver without Rust | `ASHMEM` |
| replaced by CGROUP_SCHEDTUNE (on): private crownlte compat controller, kernel/sched/stune_compat.c (8819c221c) | `SCHED_TUNE` |
| replaced by EXYNOS9810_ACPM_TMU; generic driver kept off (crownlte_android.fragment) | `EXYNOS_THERMAL` |
| replaced by PSTORE_COMPRESS | `PSTORE_ZLIB_COMPRESS` |
| replaced by SCSI_UFS_EXYNOS9810 (generic driver off: crownlte_android.fragment) | `SCSI_UFS_EXYNOS` |
| zram selects algorithms with ZRAM_BACKEND_* in 6.12: ZRAM_BACKEND_LZO enabled here (lz4, zstd already on) | `CRYPTO_LZO` |

### intentionally off (44)

| Symbol | 4.9 | int16 | Note |
|---|---|---|---|
| `ARM64_MODULE_CMODEL_LARGE` | y | not in 6.12 | android-config.txt (built-in only, MODULES off) |
| `ARM64_MODULE_PLTS` | y | not in 6.12 | android-config.txt (built-in only, MODULES off) |
| `ARM_ARCH_TIMER_EVTSTREAM` | y | off | efficiency-1.md (WFE event stream only, no idle effect) |
| `ARM_PMU` | y | off | crownlte_android.fragment (would bind the cortex-a55/mongoose PMU nodes); means no hardware counters for simpleperf |
| `BOOTPARAM_SOFTLOCKUP_PANIC` | y | off | integration-7.md (soft lockups are reported only) |
| `BRIDGE_NETFILTER` | y | off | S3: owner container uses host networking (no bridge); br_netfilter has per-netns cost before any bridge; available on demand (4.3) |
| `BT` | y | off | bluetooth-port.md (UART + userspace stack) |
| `BT_BREDR` | y | absent (deps unmet) | bluetooth-port.md (UART + userspace stack) |
| `BT_HS` | y | not in 6.12 | bluetooth-port.md (UART + userspace stack) |
| `BT_LE` | y | absent (deps unmet) | bluetooth-port.md (UART + userspace stack) |
| `EXYNOS_PCIE_IOMMU` | y | not in 6.12 | integration-6.md (PCIe = PCIE_EXYNOS9810 for Wi-Fi; port services forced off) |
| `HZ_100` | y | off | efficiency-1.md / c2-s2.md: HZ=250 chosen |
| `I2C_CHARDEV` | y | off | integration-10.md (no userspace I2C/SPI access, as A5b) |
| `KEYBOARD_ATKBD` | y | off | crownlte_android.fragment (no PS/2 on this SoC) |
| `LOCALVERSION_AUTO` | y | off | build naming (LOCALVERSION="-crownlte-diag") |
| `MODULES` | y | off | android-config.txt (built-in only, MODULES off) |
| `MODULES_TREE_LOOKUP` | y | absent (deps unmet) | android-config.txt (built-in only, MODULES off) |
| `MODULE_UNLOAD` | y | absent (deps unmet) | android-config.txt (built-in only, MODULES off) |
| `MODVERSIONS` | y | absent (deps unmet) | android-config.txt (built-in only, MODULES off) |
| `OF_ADDRESS_PCI` | y | not in 6.12 | integration-6.md (PCIe = PCIE_EXYNOS9810 for Wi-Fi; port services forced off) |
| `OF_PCI` | y | not in 6.12 | integration-6.md (PCIe = PCIE_EXYNOS9810 for Wi-Fi; port services forced off) |
| `OF_PCI_IRQ` | y | not in 6.12 | integration-6.md (PCIe = PCIE_EXYNOS9810 for Wi-Fi; port services forced off) |
| `PCIEAER` | y | absent (deps unmet) | integration-6.md (PCIe = PCIE_EXYNOS9810 for Wi-Fi; port services forced off) |
| `PCIEASPM` | y | off | integration-6.md (ASPM off for Wi-Fi bring-up). Wi-Fi L1.2 is a real efficiency gap tracked in wifi-port.md (L1SS/ASPM row; stage 3) |
| `PCIEASPM_DEFAULT` | y | absent (deps unmet) | integration-6.md (ASPM off for Wi-Fi bring-up). Wi-Fi L1.2 is a real efficiency gap tracked in wifi-port.md (L1SS/ASPM row; stage 3) |
| `PCIEPORTBUS` | y | off | integration-6.md (PCIe = PCIE_EXYNOS9810 for Wi-Fi; port services forced off) |
| `PCIE_IOMMU_HISTORY_LOG` | y | not in 6.12 | integration-6.md (PCIe = PCIE_EXYNOS9810 for Wi-Fi; port services forced off) |
| `PCIE_PME` | y | absent (deps unmet) | integration-6.md (PCIe = PCIE_EXYNOS9810 for Wi-Fi; port services forced off) |
| `PCI_BUS_ADDR_T_64BIT` | y | not in 6.12 | integration-6.md (PCIe = PCIE_EXYNOS9810 for Wi-Fi; port services forced off) |
| `PCI_EXYNOS` | y | off | integration-6.md (PCIe = PCIE_EXYNOS9810 for Wi-Fi; port services forced off) |
| `PCI_MSI_IRQ_DOMAIN` | y | not in 6.12 | integration-6.md (PCIe = PCIE_EXYNOS9810 for Wi-Fi; port services forced off) |
| `PM_AUTOSLEEP` | y | off | efficiency-2.md (Android suspend HAL writes /sys/power/state); android-base wants it off |
| `RANDOMIZE_MODULE_REGION_FULL` | y | absent (deps unmet) | android-config.txt (built-in only, MODULES off) |
| `RT_GROUP_SCHED` | y | off | android-base requires RT_GROUP_SCHED off (Android RT tasks fail with it) |
| `SERIO` | y | off | crownlte_android.fragment (no PS/2 on this SoC) |
| `SERIO_LIBPS2` | y | absent (deps unmet) | crownlte_android.fragment (no PS/2 on this SoC) |
| `SND_DRIVERS` | y | off | integration-10.md (as A5b) |
| `SND_PCI` | y | off | integration-10.md (as A5b) |
| `SND_SPI` | y | off | integration-10.md (as A5b) |
| `SPI_SPIDEV` | y | off | integration-10.md (no userspace I2C/SPI access, as A5b) |
| `SUSPEND_SKIP_SYNC` | y | off | S1: daily keeps sync_on_suspend=1 (6.12 default); a trial may write 0 at runtime; config-parity.md 4.2 |
| `USB_DWC3_PCI` | y | absent (deps unmet) | integration-6.md (PCIe = PCIE_EXYNOS9810 for Wi-Fi; port services forced off) |
| `USB_XHCI_PCI` | y | absent (deps unmet) | integration-6.md (PCIe = PCIE_EXYNOS9810 for Wi-Fi; port services forced off) |
| `VGA_ARB` | y | off | integration-6.md (PCIe = PCIE_EXYNOS9810 for Wi-Fi; port services forced off) |

### open (left off) (6)

| Symbol | 4.9 | int16 | Note |
|---|---|---|---|
| `ARM64_VA_BITS_39` | y | off | 6.12 has VA_BITS_48 (4-level tables); 4.9 and GKI use 39 (3-level). Efficiency question; changes the kernel VA layout |
| `BPF_LSM` | y | off | BPF-LSM programs need BTF (DEBUG_INFO_BTF + pahole: large build/size change); no known consumer |
| `ECRYPT_FS` | y | off | Lineage 23 uses FBE (fscrypt), not eCryptfs; no known consumer |
| `GPIO_SYSFS` | y | off | deprecated sysfs GPIO ABI; no known consumer (GPIO char device is available) |
| `RANDOMIZE_BASE` | y | off | KASLR: investigated, left off (no seed source; see the KASLR section) |
| `SLUB_CPU_PARTIAL` | y | off | efficiency: default y in mainline, GKI and 4.9, off in int16 with no recorded reason; changes SLUB per-CPU caching, needs a measured trial |

### debug (24)

| Symbol | 4.9 | int16 | Note |
|---|---|---|---|
| `ARM_EXYNOS_DEVFREQ_DEBUG` | y | not in 6.12 | debug instrumentation (runtime cost on a daily kernel) |
| `ATOMIC64_SELFTEST` | y | absent (deps unmet) | debug instrumentation (runtime cost on a daily kernel) |
| `CGROUP_DEBUG` | y | off | cgroup debug controller |
| `DEBUG_ATOMIC_SLEEP` | y | off | debug instrumentation (runtime cost on a daily kernel) |
| `DEBUG_EXCEPTION_STACK` | y | not in 6.12 | debug instrumentation (runtime cost on a daily kernel) |
| `DEBUG_INFO` | y | absent (deps unmet) | debug instrumentation (runtime cost on a daily kernel) |
| `DEBUG_INFO_BTF` | y | absent (deps unmet) | debug instrumentation (runtime cost on a daily kernel) |
| `DEBUG_INFO_BTF_MODULES` | y | absent (deps unmet) | debug instrumentation (runtime cost on a daily kernel) |
| `DEBUG_INFO_DWARF4` | y | off | debug instrumentation (runtime cost on a daily kernel) |
| `DEBUG_LIST` | y | off | debug instrumentation (runtime cost on a daily kernel) |
| `DEBUG_NOTIFIERS_PRINT_ELAPSED_TIME` | y | not in 6.12 | debug instrumentation (runtime cost on a daily kernel) |
| `DEBUG_UID_CPUTIME` | y | not in 6.12 | debug instrumentation (runtime cost on a daily kernel) |
| `DETECT_HUNG_TASK` | y | off | debug instrumentation (runtime cost on a daily kernel) |
| `ENABLE_MUST_CHECK` | y | not in 6.12 | debug instrumentation (runtime cost on a daily kernel) |
| `ENABLE_WARN_DEPRECATED` | y | not in 6.12 | debug instrumentation (runtime cost on a daily kernel) |
| `F2FS_CHECK_FS` | y | off | debug instrumentation (runtime cost on a daily kernel) |
| `F2FS_FAULT_INJECTION` | y | off | debug instrumentation (runtime cost on a daily kernel) |
| `HARDLOCKUP_DETECTOR_OTHER_CPU` | y | not in 6.12 | debug instrumentation (runtime cost on a daily kernel) |
| `PRINTK_PROCESS` | y | not in 6.12 | debug instrumentation (runtime cost on a daily kernel) |
| `SCHEDSTATS` | y | off | debug instrumentation (runtime cost on a daily kernel) |
| `THERMAL_EMULATION` | y | off | debug instrumentation (runtime cost on a daily kernel) |
| `TIMER_STATS` | y | not in 6.12 | debug instrumentation (runtime cost on a daily kernel) |
| `TRACING_EVENTS_GPIO` | y | not in 6.12 | debug instrumentation (runtime cost on a daily kernel) |
| `ZSMALLOC_STAT` | y | off | debug instrumentation (runtime cost on a daily kernel) |

### P1 multimedia (21)

| Symbol | 4.9 | int16 | Note |
|---|---|---|---|
| `EXYNOS_MFC_V12` | y | not in 6.12 | PARITY-GAPS P1 |
| `FRAME_VECTOR` | y | not in 6.12 | PARITY-GAPS P1 (display-port.md keeps MEDIA_SUPPORT off) |
| `MEDIA_CAMERA_SUPPORT` | y | absent (deps unmet) | PARITY-GAPS P1 (display-port.md keeps MEDIA_SUPPORT off) |
| `MEDIA_EXYNOS` | y | not in 6.12 | PARITY-GAPS P1 |
| `MEDIA_M2M1SHOT` | y | not in 6.12 | PARITY-GAPS P1 (display-port.md keeps MEDIA_SUPPORT off) |
| `MEDIA_SUBDRV_AUTOSELECT` | y | absent (deps unmet) | PARITY-GAPS P1 (display-port.md keeps MEDIA_SUPPORT off) |
| `MEDIA_SUPPORT` | y | off | PARITY-GAPS P1 (display-port.md keeps MEDIA_SUPPORT off) |
| `V4L2_MEM2MEM_DEV` | y | absent (deps unmet) | PARITY-GAPS P1 (display-port.md keeps MEDIA_SUPPORT off) |
| `V4L_PLATFORM_DRIVERS` | y | absent (deps unmet) | PARITY-GAPS P1 (display-port.md keeps MEDIA_SUPPORT off) |
| `VIDEOBUF2_CORE` | y | absent (deps unmet) | PARITY-GAPS P1 (display-port.md keeps MEDIA_SUPPORT off) |
| `VIDEOBUF2_ION` | y | not in 6.12 | PARITY-GAPS P1 (display-port.md keeps MEDIA_SUPPORT off) |
| `VIDEOBUF2_MEMOPS` | y | absent (deps unmet) | PARITY-GAPS P1 (display-port.md keeps MEDIA_SUPPORT off) |
| `VIDEO_DEV` | y | absent (deps unmet) | PARITY-GAPS P1 (display-port.md keeps MEDIA_SUPPORT off) |
| `VIDEO_EXYNOS` | y | not in 6.12 | PARITY-GAPS P1 |
| `VIDEO_EXYNOS_ASTC` | y | not in 6.12 | PARITY-GAPS P1 |
| `VIDEO_EXYNOS_MFC` | y | not in 6.12 | PARITY-GAPS P1 |
| `VIDEO_EXYNOS_REPEATER` | y | not in 6.12 | PARITY-GAPS P1 |
| `VIDEO_EXYNOS_SCALER` | y | not in 6.12 | PARITY-GAPS P1 |
| `VIDEO_EXYNOS_SMFC` | y | not in 6.12 | PARITY-GAPS P1 |
| `VIDEO_EXYNOS_TSMUX` | y | not in 6.12 | PARITY-GAPS P1 |
| `VIDEO_V4L2` | y | not in 6.12 | PARITY-GAPS P1 (display-port.md keeps MEDIA_SUPPORT off) |

### obsolete/n.a. (136)

| Reason / replacement | Symbols |
|---|---|
| arch-internal or other-arch symbol, or removed upstream; no user-visible effect on arm64 6.12 | `ARCH_CLOCKSOURCE_DATA`, `ARCH_HAS_DEVMEM_IS_ALLOWED`, `ARCH_HAS_HOLES_MEMORYMODEL`, `ARCH_HAS_SG_CHAIN`, `ARCH_HAS_UBSAN_SANITIZE_ALL`, `ARCH_PHYS_ADDR_T_64BIT`, `ARCH_SELECT_MEMORY_MODEL`, `ARCH_SPARSEMEM_DEFAULT`, `ARM64_CRYPTO`, `ARM64_SSBD`, `AUDIT_TREE`, `AUDIT_WATCH`, `BASE_FULL`, `BLOCK_COMPAT`, `CLKDEV_LOOKUP`, `CLKSRC_OF`, `CLKSRC_PROBE`, `CRYPTO_CRC32_ARM64`, `DEBUG_RODATA`, `DEBUG_SET_MODULE_RONX`, `EMBEDDED`, `GENERIC_IO`, `GENERIC_IRQ_CHIP`, `GENERIC_MSI_IRQ_DOMAIN`, `HANDLE_DOMAIN_IRQ`, `HARDEN_BRANCH_PREDICTOR`, `HAVE_ARCH_HARDENED_USERCOPY`, `HAVE_ARCH_PFN_VALID`, `HAVE_CC_STACKPROTECTOR`, `HAVE_CONTEXT_TRACKING`, `HAVE_DEBUG_BUGVERBOSE`, `HAVE_DMA_API_DEBUG`, `HAVE_GENERIC_DMA_COHERENT`, `HAVE_GENERIC_RCU_GUP`, `HAVE_HARDENED_USERCOPY_ALLOCATOR`, `HAVE_MEMBLOCK`, `HAVE_MEMORY_PRESENT`, `HAVE_NET_DSA`, `HAVE_PATA_PLATFORM`, `HAVE_RCU_TABLE_FREE`, `HAVE_S3C2410_I2C`, `HAVE_S3C_RTC`, `HW_PERF_EVENTS`, `HW_RANDOM_CAVIUM`, `I2C_COMPAT`, `IOMMU_HELPER`, `KALLSYMS_BASE_RELATIVE`, `KEYS_COMPAT`, `MANDATORY_FILE_LOCKING`, `MAY_USE_DEVLINK`, `MEMCG_SWAP`, `MEMCG_SWAP_ENABLED`, `NET_CADENCE`, `NET_PACKET_ENGINE`, `NET_VENDOR_EXAR`, `NET_VENDOR_HP`, `NF_HISTORY`, `NO_BOOTMEM`, `OF_NET`, `PRINT_QUOTA_WARNING`, `RFKILL_PM`, `RWSEM_XCHGADD_ALGORITHM`, `SELECT_MEMORY_MODEL`, `SLABINFO`, `SPARSEMEM_MANUAL`, `SRCU`, `SYS_SUPPORTS_HUGETLBFS`, `UNIX_SCM`, `WLAN_VENDOR_CISCO`, `XZ_DEC_IA64`, `ZPOOL` |
| errata for cores not in the 9810 (A53/A57/Cavium/FSL/QCOM); A55 #1024718 only acts with ARM64_HW_AFDBM, which is off | `ARM64_ERRATUM_1024718`, `ARM64_ERRATUM_1188873`, `ARM64_ERRATUM_814818`, `ARM64_ERRATUM_819472`, `ARM64_ERRATUM_824069`, `ARM64_ERRATUM_826319`, `ARM64_ERRATUM_827319`, `ARM64_ERRATUM_832075`, `ARM64_ERRATUM_843419`, `ARM_ARCH_TIMER_OOL_WORKAROUND`, `CAVIUM_ERRATUM_22375`, `CAVIUM_ERRATUM_23154`, `CAVIUM_ERRATUM_27456`, `FSL_ERRATUM_A008585`, `QCOM_QDF2400_ERRATUM_0065` |
| Android-only feature dropped from ACK | `ANDROID`, `DEFERRED_INITCALLS`, `DM_ANDROID_VERITY_AT_MOST_ONCE_DEFAULT_ENABLED`, `INPUT_GPIO`, `INPUT_KEYCOMBO`, `INPUT_KEYRESET`, `MEMORY_STATE_TIME`, `NETPM`, `PPPOLAC`, `PPPOPNS`, `PROC_UID`, `SAMSUNG_FREECESS` |
| removed upstream | `BACKLIGHT_LCD_SUPPORT`, `CFG80211_REG_NOT_UPDATED`, `INTERRUPTIBLE_SYNC`, `MMC_BLOCK_BOUNCE`, `PWM_SYSFS`, `RANDOM_TRUST_BOOTLOADER`, `THERMAL_WRITABLE_TRIPS`, `TOUCHSCREEN_PROPERTIES` |
| selected automatically by a consumer when needed | `CRYPTO_ABLK_HELPER`, `CRYPTO_ARC4`, `CRYPTO_BLKCIPHER`, `CRYPTO_BLKCIPHER2`, `CRYPTO_CRYPTD`, `CRYPTO_GF128MUL`, `CRYPTO_WORKQUEUE` |
| build-only option | `BUILDTIME_EXTABLE_SORT`, `BUILD_BIN2C`, `FIRMWARE_IN_KERNEL`, `PREVENT_FIRMWARE_BUILD`, `SECTION_MISMATCH_WARN_ONLY`, `STANDALONE` |
| kernel IP autoconfiguration for NFS root; unused on Android | `IP_PNP`, `IP_PNP_BOOTP`, `IP_PNP_DHCP`, `IP_PNP_RARP` |
| S6: AOAv2 accessory audio, deprecated in Android 8.0 (API 26); the CDD says devices SHOULD NOT implement it. UAC1/UAC2 gadget functions are a different feature and stay off | `USB_CONFIGFS_F_AUDIO_SRC`, `USB_F_AUDIO_SRC` |
| fbdev mode helpers, no consumer (DPU adopt driver) | `FB_CMDLINE`, `FB_MODE_HELPERS` |
| APM X-Gene clock driver, not this SoC | `COMMON_CLK_XGENE` |
| Android uses netlink uevents (ueventd); usermode helper is static | `UEVENT_HELPER` |
| Wolfson Arizona codec LDO, not on this board | `REGULATOR_ARIZONA_LDO1` |
| gtco driver removed upstream; usbhid/hid-generic covers these tablets | `TABLET_USB_GTCO` |
| no /dev/ram user on Android 16 (initramfs) | `BLK_DEV_RAM` |
| no RAS/EDAC hardware | `RAS` |
| not upstream; Mad Catz devices use HID_SAITEK (enabled) or hid-generic | `HID_MADCATZ` |
| tty ldisc autoload needs MODULES (off) | `LDISC_AUTOLOAD` |
| without PARTITION_ADVANCED the EFI and MSDOS parsers stay on (GPT on UFS, MBR on USB/SD) | `PARTITION_ADVANCED` |

### Samsung-only/hardware track (367)

| Reason / replacement | Symbols |
|---|---|
| Samsung platform driver (hardware track) | `BT_BCM43XX`, `CERTIFY_HALL`, `EXYNOS_GRAPHICS_G2D`, `EXYNOS_HDR_TUNABLE_TONEMAPPING`, `EXYNOS_IOVMM`, `EXYNOS_ITMON`, `EXYNOS_SPEEDY`, `EXYRNG_USE_CRYPTOMANAGER`, `GPIO_PCAL6524`, `HALL`, `HALL_EVENT_REVERSE`, `HALL_NEW_NODE`, `HW_RANDOM_EXYNOS_SWD`, `I2C_SAMSUNG_HWACG`, `INPUT_TOUCHSCREEN_TCLMV2`, `LEDS_IRIS_IRLED_SUPPORT`, `LEDS_MAX77705_RGB`, `LEDS_S2MPB02`, `MFD_MAX77705`, `MFD_S2MPB02`, `MMC_DW_64BIT_DESC`, `MMC_DW_DEBUG`, `MMC_DW_FORCE_32BIT_SFR_RW`, `MMC_DW_IDMAC`, `PHY_EXYNOS9810_MIPI`, `PHY_EXYNOS_DISPLAYPORT`, `REGULATOR_S2MPB02`, `REGULATOR_S2MPB03`, `RTC_ALARM_BOOT`, `SCSI_UFS_ASYNC_RELINK`, `SCSI_UFS_CMD_LOGGING`, `SCSI_UFS_EXYNOS_FMP`, `SENSORS_SEC_THERMISTOR`, `SERIAL_SAMSUNG_HWACG`, `SERIAL_SAMSUNG_UARTS_4`, `SND_SOC_MAX98512`, `SND_SOC_MAXIM_DSM`, `SND_SOC_MAXIM_DSM_CAL`, `TOUCHSCREEN_DUMP_MODE`, `TRACE`, `UFS_DATA_LOG`, `UFS_DATA_LOG_MAGIC_CODE`, `UFS_SRPMB` |
| display track | `DECON_BLOCKING_MODE`, `DECON_BTS_LEGACY`, `DECON_EVENT_LOG`, `DECON_HIBER`, `DISPLAY_USE_INFO`, `DISP_PMIC_SSD`, `DPU_2_0_FENCE`, `DPU_2_0_RELEASE_FENCES`, `EXTEND_LIVE_CLOCK`, `EXYNOS_AFBC`, `EXYNOS_COMMON_PANEL`, `EXYNOS_DECON_9810`, `EXYNOS_DECON_FB`, `EXYNOS_DECON_LCD`, `EXYNOS_DECON_LCD_COPR`, `EXYNOS_DECON_LCD_S6E3HA8`, `EXYNOS_DECON_LCD_SPI`, `EXYNOS_DECON_LCD_SYSFS`, `EXYNOS_DECON_LCD_TUNING`, `EXYNOS_DECON_MDNIE_LITE`, `EXYNOS_DISPLAYPORT`, `EXYNOS_DPP`, `EXYNOS_DSIM_DITHER`, `EXYNOS_HIBERNATION_THREAD`, `EXYNOS_MIPI_DSIM`, `EXYNOS_MULTIRESOLUTION`, `FB_WINDOW_UPDATE`, `LOGGING_BIGDATA_BUG`, `PANEL_AID_DIMMING`, `PANEL_BACKLIGHT_PAC_3_0`, `SEC_DISPLAYPORT_BIGDATA`, `SELF_MOVE_3PX`, `SUPPORT_AFC`, `SUPPORT_AOD_BL`, `SUPPORT_DDI_FLASH`, `SUPPORT_DIM_FLASH`, `SUPPORT_DOZE`, `SUPPORT_DSU`, `SUPPORT_GRAM_CHECKSUM`, `SUPPORT_HMD`, `SUPPORT_POC_FLASH` |
| Samsung sec_debug infrastructure (not ported) | `ARGOS`, `SAMSUNG_PRODUCT_SHIP`, `SEC_AVC_LOG`, `SEC_BOOTSTAT`, `SEC_DEBUG`, `SEC_DEBUG_AUTO_SUMMARY`, `SEC_DEBUG_BRANCH_VERIFIER`, `SEC_DEBUG_EXTRA_INFO`, `SEC_DEBUG_HW_PARAM`, `SEC_DEBUG_INIT_EXIT_PANIC`, `SEC_DEBUG_INIT_LOG`, `SEC_DEBUG_LAST_KMSG`, `SEC_DEBUG_PPMPU`, `SEC_DEBUG_RESET_REASON`, `SEC_DEBUG_SOFTDOG_PWDT`, `SEC_DEBUG_TSP_LOG`, `SEC_DEBUG_UPLOAD`, `SEC_DUMP_SUMMARY`, `SEC_EXT`, `SEC_HEAVY_TASK_CPU`, `SEC_HQM_DEVICE`, `SEC_NAD`, `SEC_NAD_API`, `SEC_NAD_BALANCER`, `SEC_PARAM`, `SEC_PM`, `SEC_PM_BIGDATA`, `SEC_PM_DEBUG`, `SEC_REBOOT`, `SEC_SUPPORT_SECOND_NAD`, `SEC_SUPPORT_VST`, `SEC_SYSFS`, `SEC_UPLOAD` |
| camera track | `AF_HOST_CONTROL`, `CAMERA_ACT_AK737X_OBJ`, `CAMERA_ACT_SELECT`, `CAMERA_APERTURE_AK7372_OBJ`, `CAMERA_CIS_2L3_OBJ`, `CAMERA_CIS_3H1_OBJ`, `CAMERA_CIS_3M3_OBJ`, `CAMERA_CIS_5F1_OBJ`, `CAMERA_CIS_SELECT`, `CAMERA_CROWN`, `CAMERA_EEPROM_SUPPORT_FRONT`, `CAMERA_FLASH_S2MPB02_OBJ`, `CAMERA_FLASH_SELECT`, `CAMERA_MC_SCALER_VER2_USE`, `CAMERA_PDP`, `CSIS_V5_1`, `DCP_V1_0`, `EXYNOS_DEVICE_MIPI_CSIS_VER4`, `EXYNOS_FIMC_IS`, `FIMC_IS_V6_0_0`, `MC_SCALER_V4_0`, `OIS_USE`, `OIS_USE_RUMBA_S6`, `SECURE_CAMERA_USE`, `SENSOR_RETENTION_USE`, `TORCH_CURRENT_CHANGE_SUPPORT`, `USE_CSI_DMAOUT_FEATURE`, `USE_DIRECT_IS_CONTROL`, `USE_HW_API_COMMON`, `USE_SENSOR_GROUP`, `USE_SIGNED_BINARY`, `VENDER_MCD`, `VIDEO_EXYNOS_FIMC_IS2` |
| sensors track (SSP) | `BCM_GPS_SPI_DRIVER`, `SENSORS_MULTIPLE_GLASS_TYPE`, `SENSORS_SSP`, `SENSORS_SSP_AK09918`, `SENSORS_SSP_CROWN`, `SENSORS_SSP_HIFI_BATCHING`, `SENSORS_SSP_INTERRUPT_GYRO_SENSOR`, `SENSORS_SSP_IRDATA_FOR_CAMERA`, `SENSORS_SSP_LIGHT_COLORID`, `SENSORS_SSP_LIGHT_MAX_GAIN_2BYTE`, `SENSORS_SSP_LIGHT_REPORT_LUX`, `SENSORS_SSP_LPS22H`, `SENSORS_SSP_LSM6DSL`, `SENSORS_SSP_MAGNETIC_COMMON`, `SENSORS_SSP_MOBEAM`, `SENSORS_SSP_PROX_AUTOCAL_AMS`, `SENSORS_SSP_SENSORHUB`, `SENSORS_SSP_THERMISTOR`, `SENSORS_SSP_TMD4906`, `SENSORS_SX9320`, `SENSORS_SYSFS`, `SSP_MOTOR_CALLBACK`, `SSP_SUPPORT_MAGNETIC_OVERFLOW` |
| Exynos SoC infra (replaced by crownlte drivers where needed) | `CMUCAL_DEBUG`, `ECT_DUMP`, `EXYNOS_CONTENT_PATH_PROTECTION`, `EXYNOS_DVFS_MANAGER`, `EXYNOS_FLEXPMU_DBG`, `EXYNOS_HOTPLUG_GOVERNOR`, `EXYNOS_KERNEL_PROTECTION`, `EXYNOS_MCINFO`, `EXYNOS_PD`, `EXYNOS_PM_DVS`, `EXYNOS_REBOOT`, `EXYNOS_SDM`, `EXYNOS_SECURE_LOG`, `EXYNOS_SNAPSHOT_LOGGING_SMC_CALL`, `MCINFO_SYSFS`, `SAMSUNG_VST_CAL`, `USI`, `USI_V2` |
| battery/charger track (MAX77705 RO + chg-49) | `AFC_CHARGER_MODE`, `BATTERY_AGE_FORECAST`, `BATTERY_CISD`, `BATTERY_NOTIFIER`, `BATTERY_SAMSUNG`, `BATTERY_SAMSUNG_V2`, `BATTERY_SWELLING`, `CALC_TIME_TO_FULL`, `CHARGER_MAX77705`, `CHARGER_MAX77705_OTG_LIMIT`, `FUELGAUGE_MAX77705`, `MAX77705_CHECK_B2SOVRC`, `QH_ALGORITHM`, `SUPPORT_HV_CTRL`, `WIRELESS_CHARGER_MFC`, `WIRELESS_FIRMWARE_65`, `WIRELESS_FIRMWARE_UPDATE` |
| Exynos snapshot/debug (not ported) | `EXYNOS_SNAPSHOT`, `EXYNOS_SNAPSHOT_ACPM`, `EXYNOS_SNAPSHOT_CLK`, `EXYNOS_SNAPSHOT_CRASH_KEY`, `EXYNOS_SNAPSHOT_DM`, `EXYNOS_SNAPSHOT_FREQ`, `EXYNOS_SNAPSHOT_HRTIMER`, `EXYNOS_SNAPSHOT_I2C`, `EXYNOS_SNAPSHOT_IRQ_EXIT`, `EXYNOS_SNAPSHOT_PANIC_REBOOT`, `EXYNOS_SNAPSHOT_PMU`, `EXYNOS_SNAPSHOT_REGULATOR`, `EXYNOS_SNAPSHOT_SPI`, `EXYNOS_SNAPSHOT_THERMAL`, `EXYNOS_SNAPSHOT_UART`, `EXYNOS_SNAPSHOT_WATCHDOG_RESET` |
| GPU track (Mali, crownlte-mali) | `MALI_BIFROST_R38P1`, `MALI_DDK_VERSION`, `MALI_DEBUG_KERNEL_SYSFS`, `MALI_DEBUG_SYS`, `MALI_DVFS`, `MALI_EXYNOS_BTS_MO`, `MALI_EXYNOS_CLOCK`, `MALI_EXYNOS_CL_BOOST`, `MALI_EXYNOS_DEBUG`, `MALI_EXYNOS_DEVICETREE`, `MALI_EXYNOS_DVFS`, `MALI_EXYNOS_PM`, `MALI_EXYNOS_QOS`, `MALI_EXYNOS_RTPM`, `MALI_EXYNOS_THERMAL` |
| Samsung block/fs/proc logging and tuning (not upstream) | `BALANCE_ANON_FILE_RECLAIM`, `BLOCK_SUPPORT_STLOG`, `FAT_SUPPORT_STLOG`, `FAT_UEVENT`, `FAT_VIRTUAL_XATTR`, `JOURNAL_DATA_TAG`, `KNOX_NCM`, `LARGE_DIRTY_BUFFER`, `MMC_BLOCK_DEFERRED_RESUME`, `MMC_SUPPORT_STLOG`, `PROC_DLOG`, `PROC_FSLOG`, `PROC_PARSE_OPTION_ON_MOUNT`, `PROC_STLOG`, `SECURITY_PERF_EVENTS_RESTRICT` |
| modem track | `CP_RAM_LOGGING`, `CP_SECURE_BOOT`, `CP_ZEROCOPY`, `HW_REV_DETECT`, `KLAT`, `LINK_DEVICE_NAPI`, `LINK_DEVICE_SHMEM`, `MCU_IPC`, `MODEM_IF_NET_GRO`, `MODEM_IF_QOS`, `SEC_MODEM_SS310AP`, `SEC_SIPC_MODEM_IF`, `SHM_IPC`, `UMTS_MODEM_SS310AP` |
| Samsung USB gadget/PHY extensions (USB track) | `PHY_EXYNOS_USBDRD`, `PHY_SAMSUNG_USB_CAL`, `USB_ANDROID_SAMSUNG_COMPOSITE`, `USB_ANDROID_SAMSUNG_DISABLE_U1_U2`, `USB_CONFIGFS_F_CONN_GADGET`, `USB_CONFIGFS_F_DM`, `USB_DUN_SUPPORT`, `USB_F_CONN_GADGET`, `USB_NCM_SUPPORT_MTU_CHANGE`, `USB_RNDIS_MULTIPACKET` |
| USB track (Samsung usb_notify) | `USB_DEBUG_DETAILED_LOG`, `USB_EXTERNAL_NOTIFY`, `USB_HMT_SAMSUNG_INPUT`, `USB_HOST_NOTIFY`, `USB_HOST_SAMSUNG_FEATURE`, `USB_HW_PARAM`, `USB_NOTIFIER`, `USB_NOTIFY_LAYER`, `USB_NOTIFY_PROC_LOG`, `USB_STORAGE_DETECT` |
| audio track | `SEC_SND_ADAPTATION`, `SND_SOC_SAMSUNG_ABOX`, `SND_SOC_SAMSUNG_AUDIO`, `SND_SOC_SAMSUNG_DISPLAYPORT`, `SND_SOC_SAMSUNG_EXYNOS9810`, `SND_SOC_SAMSUNG_EXYNOS9810_MAX98512`, `SND_SOC_SAMSUNG_MAILBOX`, `SND_SOC_SAMSUNG_STAR_ASHETON`, `SND_SOC_SAMSUNG_VTS` |
| USB-C/MUIC track | `HICCUP_CHARGER`, `HV_MUIC_MAX77705_AFC`, `MUIC_MAX77705`, `MUIC_MAX77705_CCIC`, `MUIC_NOTIFIER`, `MUIC_SUPPORT_CCIC`, `USE_MUIC`, `USE_SAFEOUT` |
| thermal/GPU track (devfreq cooling, hwmon, GPU memory tracepoint) | `DEVFREQ_THERMAL`, `GPU_THERMAL`, `GPU_TRACEPOINTS`, `HWMON`, `ISP_THERMAL`, `THERMAL_HWMON`, `TRACE_GPU_MEM` |
| NFC track | `ESE_P3_LSI`, `ESE_SECURE`, `SAMSUNG_NFC`, `SEC_NFC`, `SEC_NFC_LOGGER` |
| PL330 DMA: audio/SPI hardware track | `DMADEVICES`, `DMA_ENGINE`, `DMA_OF`, `PL330_DMA`, `SAMSUNG_DMADEV` |
| Samsung debug infrastructure | `SEC_ABC`, `SEC_ABC_HUB`, `SEC_ABC_HUB_BOOTC`, `SEC_ABC_HUB_COND`, `SEC_STI` |
| USB-C/PD track | `CCIC_ALTERNATE_MODE`, `CCIC_LPM_ENABLE`, `CCIC_MAX77705`, `CCIC_NOTIFIER`, `CCIC_S2MM005` |
| NPU/IVA/SCore track | `EXYNOS_IVA`, `EXYNOS_SCORE`, `EXYNOS_SCORE_V2`, `VISION_SUPPORT` |
| GPS track | `GPS_BCM47531`, `GPS_BCM4773`, `GPS_BCMxxxxx` |
| Samsung out-of-tree HID (Gear VR, Book Cover keyboard); hid-generic covers basic input | `HID_OVR`, `HID_SYNAPTICS_BT`, `HID_TVR` |
| Android switch class (obsolete; extcon) | `ANDROID_SWITCH`, `SWITCH` |
| DisplayPort/HDCP track | `EXYNOS_HDCP2`, `HDCP2_DP_ENABLE` |
| S Pen (Wacom W9018) track | `EPEN_WACOM_W9018`, `INPUT_WACOM` |
| bus QoS (BTS) track | `EXYNOS9810_BTS`, `EXYNOS_BTS` |
| fingerprint track | `SENSORS_ET5XX`, `SENSORS_FINGERPRINT` |
| haptics track | `MOTOR_DRV_MAX77705`, `SEC_HAPTIC` |
| ARM DS-5 profiler (debug) | `GATOR` |
| I2C mux hardware (camera/sensor track) | `I2C_MUX` |
| IIO triggers: sensors track (SSP) | `IIO_TRIGGER` |
| SD card inline crypto (FMP): storage/SD track | `MMC_CRYPTO` |
| SPI bit-bang helper for Samsung SPI drivers (sensors/IR track) | `SPI_BITBANG` |
| USB-C track | `USB_TYPEC_MANAGER_NOTIFIER` |
| USB-C/PD track (hardware-survey #13, G-PD) | `TYPEC` |
| USB/charger notifier (Samsung) | `VBUS_NOTIFIER` |
| clock (cal-if) track | `COMPOSITE_CLK_SAMSUNG` |
| heart-rate sensor track | `SENSORS_MAX86915` |
| modem track (Samsung CP IPC) | `PHONET` |
| storage crypto (FMP) track | `EXYNOS_FMP` |
| thermal (replaced by EXYNOS9810_ACPM_TMU) | `EXYNOS_ACPM_THERMAL` |

## 7. Fix round 1 (GPT Sol 6.2 high, R1 on `6fa7e0ca9` + `c0cf63cd8`)

Every cited code location was re-read in this tree (or in `/root/crownlte-hid-kernel` for 4.9)
before acting. Owner rulings were applied as given; where the evidence disagreed with a ruling or a
review statement, the evidence is recorded.

| S | Sol | Verified | Change |
|---|---|---|---|
| S1 | keep `sync_on_suspend=1` | yes: `suspend.c:642-654`; `bdi_wq` not freezable (`backing-dev.c:493-501`); f2fs `SBI_CP_DISABLED` paths (`file.c:300-309,402-404`, `super.c:1803-1823`) | `SUSPEND_SKIP_SYNC=y` removed from the fragment (owner ruling). Section 4.2 rewritten (the "writeback is freezable" claim was wrong). `checkpoint=disable` note added here and to `ufs-write-plan.md` (W5). |
| S2 | correct the 4.9 KASLR evidence | yes: 4.9 `mm/init.c:569-590` consumes `kaslr_region=` (my first grep was truncated by `head`); seed zeroed in place (`kaslr.c:28-44`) | Section 3 separates sboot physical reservation from virtual KASLR; native BOOT must keep the `sboot-kaslr` reservation (6.12 has no `kaslr_region=` handler; the daily DTB has the node); the `kptr_restrict=0` check is removed and replaced by a read-only boot-log check. KASLR stays off. |
| S3 | bridge policy, firewall coexistence | yes: br_netfilter hooks per netns on first bridge (`br_netfilter_hooks.c:1117-1140`), defaults on (`1252-1259`); nft base-chain hook registration (`nf_tables_api.c:381`) | Owner ruling: container uses host mode, and br_netfilter is not free before a bridge exists (per-netns state + sysctl table + netdev notifier from boot), so `BRIDGE_NETFILTER` is **dropped** and listed as available on demand. Section 4.3 records the owner's backend facts and the validation list. |
| S4 | `NF_LOG_IPV4` redundant; bridge ct limitation | yes: `net/ipv4/netfilter/Kconfig:80-86`, `NF_LOG_SYSLOG=y` at base config; `NF_CONNTRACK_BRIDGE` off; `nft_ct.c:507` / `nf_conntrack_proto.c:483-492` | `NF_LOG_IPV4` removed (now "renamed/replaced" in section 6); `NF_CONNTRACK_BRIDGE` kept off and the limitation documented (4.3, fragment comment). |
| S5 | cgroup / AF_XDP effects | yes: `device_cgroup.c:815-870`, `dev.c:4017-4039,4472`, `xsk.c:1696-1707,1747-1796` | The blanket "unused by Android" claim is replaced by the per-option effects in 4.3, with the owner's mounted v1 controllers. Container cgroup use is acceptance item A3. |
| S6 | ASHMEM, accessory audio, Wi-Fi L1.2 | ASHMEM: yes (`ASHMEM_C=y`, `drivers/staging/android/Kconfig:13-22`). Accessory audio: Sol says "open, use-dependent gap"; **owner ruling, verified**: AOAv2 audio is deprecated since Android 8.0 (API 26) and the CDD says devices SHOULD NOT implement it (source.android.com AOA 2.0 page and Android 8.0 CDD). L1.2: yes (wifi-port.md L1SS/ASPM row and stage 3) | `ASHMEM` -> renamed/replaced (`ASHMEM_C`). `USB_CONFIGFS_F_AUDIO_SRC`/`USB_F_AUDIO_SRC` -> obsolete (Android removed the feature); the false "UAC2 replaces it" note is gone (UAC gadgets are a different feature and stay off). `PCIEASPM` row cross-references the Wi-Fi L1.2 efficiency gap. `SLUB_CPU_PARTIAL` and VA bits stay open as measured follow-ups. |
| S7 | removable storage | yes: config lines 3950, 3965, 5549, 5553, 5555-5556, 5678 | New section 4.5; sdFAT row notes the missing virtual xattr/uevents; NTFS listed as optional; vold/app checks in A7. |
| S8 | idle cost and hwrng | ipset 2 KiB/netns: yes (`ip_set_core.c:2370-2386`); nftables per-net init: yes; RFKill LED triggers: yes (`rfkill/core.c:204-217,1434`); hwrng buffers: yes. SMCCC TRNG: Sol's "if firmware advertises it, the driver can start the fill thread" is right in general, but on this platform discovery never runs (PSCI 0.1, `psci.c:619,673`), so it cannot bind | 4.1 and 4.4 rewritten: no "allocates nothing" or "no new SMC" claims; first-trial observations for the TRNG listed (A12). |
| S9 | exact margins | yes: header `image_size` 0x02390000 (first build); decoded DTBs: next fixed reservation 0xa0000000; 192 MiB reusable CMA pool; r12 header body 34,510,864 B against 68,149,248 B | 4.1 labels the fixed-address clearance and the packing estimate separately and requires the packer checks (`pack-rom-ram.py:74,95-101`) on the first parity pack. Numbers updated for the fix-round-1 Image. |
| S10 | daily-use acceptance | n/a (process) | New section 5 (A1-A13), with the owner's runtime facts (made executable in fix round 2). |

**Owner items.**
- *schedtune.* The ruling said `/dev/stune` "does not exist in 6.12 (uclamp replaces it)". That holds
  for upstream 6.12 but **not for this tree**: int16 has `CGROUP_SCHEDTUNE=y`
  (`init/Kconfig:1047`, `kernel/sched/stune_compat.c`, commit `8819c221c`), and every 6.12
  ROM-in-RAM trial logs `schedtune: real legacy groups with SPC and wake-up preference adapter`.
  The vendor `cgroups.json` declares the controller as non-optional; the trial logcat checked shows
  no schedtune setup failure. The section 6 classification of `SCHED_TUNE` is corrected to "replaced
  by `CGROUP_SCHEDTUNE`". It stays a runtime acceptance item (A6).
- *SMCCC TRNG.* `HW_RANDOM_ARM_SMCCC_TRNG` was enabled by this branch (default with `HW_RANDOM`); it
  cannot bind under PSCI 0.1 (4.4). No 6.12 trial kmsg has an `smccc`/`trng` line; 4.9 has no SMCCC
  TRNG support. Firmware support is unknown; A12 lists what the first trial must observe.

## 8. Fix round 2 (GPT Sol 6.2 high, R2: S11-S14; docs only)

Sol R2 confirmed the config byte for byte (merge_config + olddefconfig reproduce the committed
config and the Image's embedded config; 414 symbol changes accounted for) and confirmed the
schedtune and SMCCC/PSCI 0.1 findings. No config change and no rebuild in this round; Image stays
`3d8b6d861946253c...`.

| S | Sol | Verified | Change |
|---|---|---|---|
| S11 (high) | W5 overstates the `checkpoint=disable` rollback | yes: pinned files go in place before the CP-disabled rule (`data.c:2873-2886`), pin flag loaded from disk (`f2fs.h:3390`), `CP_PAUSE` written on entry (`super.c:2391`), preceded by possible urgent GC + `sync_filesystem()`. ~~**Additional finding:** cold-extension files go in place too~~ **withdrawn in fix round 3 (S15):** `need_inplace_update()` checks `f2fs_should_update_outplace()` first, which forces out-of-place writes for unpinned checkpointed blocks in this mode; only pinned files are exempt. **Also:** `F2FS_IOC_GET_PIN_FILE` returns `i_gc_failures` (4.9 `file.c:3290-3297`, 6.12 `file.c:3598-3606`), so a pinned file with no GC failures reads 0: the ioctl cannot prove a file is unpinned | 4.2 and `ufs-write-plan.md` W5 state the rollback limits; W5 is now a GATE with a read-only D-step (D-PIN) and a disposable-copy recovery test (both rewritten in fix round 3: D-PIN uses `FS_IOC_GETFLAGS`/`FS_NOCOW_FL`, the rehearsal goes through the real 4.9 path). Pinners found in the Lineage 23 binaries (`rom-ram/testroot`): `gsid` and `libfs_mgr` (libfiemap: DSU / snapshot images under `/data/gsi`), `uncrypt` (pins the OTA package for block-map install), and f2fs swap files (`f2fs_swap_activate()` sets `FI_PIN_FILE`, `data.c:4416`). apexd and bpf "pinned" strings are BPF/loop, not f2fs pins |
| S12 (medium) | the 4.9 boot-log check cannot measure the virtual offset | yes: `lib/vsprintf.c:1580-1588` hashes `%p`; the build-matched last_kmsg shows `(ptrval)` | Section 3: seed and physical-reservation checks kept (pending phone reads); virtual offset **INCONCLUSIVE** (no build-matched "Kernel Offset:" line in `ref-last_kmsg.bin` or `research/diagnostic-capture/`; kallsyms is zeroed at `kptr_restrict=2`). A13 moved to section 3 |
| S13 (medium) | make A1-A13 executable | n/a (process) | Section 5 rewritten: boot mode, fixture, procedure, pass, fail and status per case; hardware-gated cases BLOCKED until their gate (W5, G-OTG, G-SD, Bluetooth). A2 names the injector (Zygisk Next, `zygisksu`) and the framework on top (zygisk_vector); A6 names vendor profiles (MaxPerformance, HighEnergySaving, CpuPolicySpread); A7 split into accessories and a FAT/exFAT SD case; A11 split into read-only trial (RR) and writable daily (gated on W5 evidence) |
| S14 (low) | 31 DTBs; PSCI >= 1.0 for SMCCC discovery | yes: 31 `.dtb`, 31 `.dtb.cmd`, all identical to int16's; `psci.c:655-681` | 4.1 and 4.4 corrected |

**Recorded, not acted on (config untouched this round).**
- zram backends: 4.9 offers `lzo lz4 deflate [zstd]` *(owner phone, `mods-raw.txt`)*; 6.12 has
  lz4, zstd and lzo(-rle), but `ZRAM_BACKEND_DEFLATE` is off. The owner uses zstd. Open parity item,
  one config line if wanted.

## 9. Fix round 3 (GPT Sol 6.2 high, R3 on `9c2a05cda`: S15-S21; docs only; final round for this branch)

Sol R3: S12 and S14 resolved; config still byte-identical. No config change, no rebuild; Image
stays `3d8b6d861946253c...`. Per the owner, W5 in `ufs-write-plan.md` is now marked as a
**requirements list** whose design is completed and reviewed in its own stage before any USERDATA
write, not as a final design.

| S | Sol | Verified | Change |
|---|---|---|---|
| S15 (high) | checkpointed cold files are protected unless pinned | yes: `need_inplace_update()` calls `f2fs_should_update_outplace()` first (`data.c:2929-2936`); that returns false for pinned files and true for `SBI_CP_DISABLED` + checkpointed old block (`data.c:2889-2927`); an invalid old address counts as checkpointed (`segment.c:2665-2666`), so the extent-cache shortcut (`data.c:2958-2960`) goes through the same rule; the cold hint is also settable through `system.advise` (`xattr.c:145-169`) | My fix-round-2 "cold files go in place" finding is **withdrawn** (§8 row marked). §4.2 and W5 R1 now say: unpinned checkpointed blocks are always out of place in this mode, pinned files are the only exception. The rehearsal uses an unpinned cold file as the negative control and the pinned overwrite as the positive control (W5 R4) |
| S16 (high) | D-PIN has a conclusive live read-only interface | yes: 4.9 at `8665533d` `f2fs_ioc_getflags()` sets `FS_NOCOW_FL` from `FI_PIN_FILE` (`fs/f2fs/file.c:1972-1973`; `FS_NOCOW_FL` is in the gettable mask, `F2FS_GETTABLE_FS_FL`, `file.c:1906-1919`); `system.advise` reads `i_advise` (`xattr.c:99-103`) | W5 R2 is a concrete read-only procedure: `FS_IOC_GETFLAGS` walker (`O_RDONLY|O_NOATIME|O_NOFOLLOW`), dedup by dev+inode, unknowns reported, writers quiesced before the final inventory, coverage recorded, optional cold hint; offline corroboration only on an enforced read-only copy (f2fs-tools open `O_RDWR`). `F2FS_IOC_GET_PIN_FILE` kept only as the example of what not to use |
| S17 (high) | writers outside the rollback | yes: `f2fs_swap_activate()` pins (`data.c:4416`); `extension_list` sysfs writes commit the superblock (`sysfs.c:490-520`); remount can re-enable checkpoints (`super.c:2700-2716`); the Lineage 23 `uncrypt` binary carries the f2fs pin call and the `encryptable:`/`encrypted:` block-map path; the vendor fstab mounts USERDATA with `discard` | W5 R3 lists them; the first trial excludes raw USERDATA writes, trim, superblock-changing operations and checkpoint-re-enabling remounts; the stage table makes a completed, reviewed W5 the prerequisite to any owner USERDATA write |
| S18 (high) | rehearse through the real 4.9 path | yes: vendor fstab USERDATA `latemount,wait,check,...` (`rom-ram/testroot/vendor/etc/fstab.samsungexynos9810`); 4.9 skips roll-forward on `CP_DISABLED_FLAG` (`super.c:3734`) and calls `f2fs_enable_checkpoint()` on a normal writable mount (`super.c:3786`) | W5 R4: disposable media, `CP_PAUSE` version recorded and checked not to advance, crash mechanism fixed in advance, build-matched 4.9 mount + Lineage `check` sequence, checker result recorded before repairs, explicit pass criteria; a 6.12-only host rehearsal leaves W5 blocked. The "fsync()ed data rolls back" sentence is replaced: `fsync()` gives no normal durability guarantee and pinned in-place data can persist |
| S19 (medium) | A9 cannot run on RR | yes: integration-14.md USB scope (g1 cannot bind while PID1's `crownlte_diag` owns the only UDC) | A9 BLOCKED on RR; runs on a gadget-capable fixture (DB, or a dedicated RR test that assigns the UDC to g1), checking that `midi` is linked into the active config and the host enumerates it |
| S20 (medium) | real suspend evidence; A11 criteria | yes: `exynos9810-sleep.c` prints `deep cycle: ... %llu ms` with the platform outcome; vendor fstab `fsync_mode=nobarrier`; `file.c:402` skips the flush for `FSYNC_MODE_NOBARRIER` | A4/A11 use a `deep cycle:` *slept* outcome (A4: >= 300000 ms, 20 min timeout -> INVALID); A11a gets guard evidence and failure outcomes (READY on RR); A11b uses a disposable writable fixture with checkpoint-enabled options, posix vs nobarrier, a checksummed canary and a controlled reset (BLOCKED) |
| S21 (medium) | tighten A3/A5/A6/A7/A10/A12 | zram same-filled pages counted separately (`zram_drv.c:2560-2566`); `orig_data_size` includes them (`pages_stored` incremented on the shared `out:` path, `zram_drv.c:2671`); SMCCC 1.1 calls are inline (`arm_smccc_1_1_invoke`), so the kprobes go on the driver's `smccc_trng_probe`/`smccc_trng_read` | A3 names `/dev/block/sda` with existence check and the 49 errno, plus the cgroup mode; A5 uses seeded non-uniform pages, the 49 top-15 app set, >= 1 GiB swap growth, ratio (orig - same x 4096) / compr >= 2.0, INVALID on insufficient pressure; A6 applies the named profiles (incl. CpuPolicySpread) through a test binary: PENDING FIXTURE on RR, BLOCKED on DB; A7 uses the owner's list and 4.9 behaviour with FAT32 + exFAT OTG sticks, A7b is the SD path; A10 split into read-only capture (normalized, listed deltas), traffic (IPv6 SKIPPED when absent) and an nft/ipset smoke test; A12 names its instrumentation (PSCI dmesg lines at boot, kprobes at runtime) |

**This branch is done** after this round: config `46362bd61`, docs through this commit. W5 (and
D-PIN as its own owner-approved read-only step) continue in the UFS write track.
