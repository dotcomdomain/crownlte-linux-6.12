# crownlte 4.9 -> 6.12 kernel config parity

Date: 2026-11-19. Build-only work; the phone was not used.

Branch `crownlte-config-parity` on int16 `e98ad47f0`. Scope: PARITY-GAPS.md items P2 (USB host
classes), P3 (containers/root, kernel config part), P4 (security) and P5 (suspend sync). P1
(multimedia) is out of scope.

## 1. Method

- 4.9: `/proc/config.gz` from the owner's phone (4.9.337, D0 2026-11-19, `config-4.9.gz`).
- 6.12: the int16 build `.config` (`/mnt/ssd/int16-out/.config`, md5 `920376940eb5...`), which is
  `arch/arm64/configs/crownlte-int14.config` after olddefconfig (identical).
- Every option that is `=y` or `=m` in 4.9 and not `=y` in 6.12 was listed, including symbols that are
  absent from the 6.12 `.config`. Each absent symbol was looked up in the Kconfig files of both trees
  (6.12: this tree; 4.9: `/root/crownlte-hid-kernel`) to tell "defined in 6.12 but dependencies unmet"
  from "does not exist in 6.12", and to find where 4.9 defined it (Samsung driver directories).
- Reference for P3: this tree's `arch/arm64/configs/gki_defconfig` (android16-6.12).

Result: **837** options.

| 6.12 state | Count |
|---|---|
| explicitly off (`# ... is not set`) | 157 |
| absent, defined in 6.12 (dependencies unmet) | 119 |
| absent, not defined in 6.12 | 561 |

## 2. What this branch changes

One config commit:
- `arch/arm64/configs/crownlte_parity.fragment` (new): the requested options, commented.
- `arch/arm64/configs/crownlte-int14.config` (the config the int16 build uses) regenerated:

      ARCH=arm64 LLVM=-18 scripts/kconfig/merge_config.sh -m -O $O \
          arch/arm64/configs/crownlte-int14.config arch/arm64/configs/crownlte_parity.fragment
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
| P2 HID drivers | the 61 `HID_*` / `*_FF` options 4.9 had (section 5, "enabled"), plus GKI's `HID_PLAYSTATION` + `PLAYSTATION_FF` (DualSense), `HID_STEAM`, `HID_PLANTRONICS`, `HID_BATTERY_STRENGTH`, `NINTENDO_FF` | |
| P3 IPC, cgroups, XDP | `SYSVIPC`, `CGROUP_DEVICE`, `CGROUP_NET_PRIO`, `XDP_SOCKETS`, `XDP_SOCKETS_DIAG` | `SYSVIPC_SYSCTL`, `SYSVIPC_COMPAT` |
| P3 iptables | `IP6_NF_NAT`, `IP6_NF_TARGET_MASQUERADE`, `NETFILTER_XT_MATCH_{ADDRTYPE,CONNLABEL,RECENT,SCTP}`, `NF_CONNTRACK_LABELS`, `IP_NF_MATCH_AH`, `NF_LOG_IPV4`, `BRIDGE_NETFILTER` | |
| P3 ipset | `IP_SET`, `IP_SET_HASH_IP`, `IP_SET_HASH_NET`, `NETFILTER_XT_SET` (the 4.9 set types) | `IP_SET_MAX=256` |
| P3 nftables | `NF_TABLES`, `NF_TABLES_{INET,IPV4,IPV6,BRIDGE}`, `NFT_{CT,LIMIT,LOG,MASQ,NAT,REDIR,REJECT,COMPAT}` (the 4.9 set; the 4.9 `NFT_COUNTER/META/EXTHDR/SET_*/CHAIN_*` are core in 6.12) | `NFT_REJECT_{INET,IPV4,IPV6}`, `NETFILTER_FAMILY_BRIDGE` |
| P4 | `DM_CRYPT` (+ `CRYPTO_TWOFISH`, as 4.9), `INET6_AH`, `HW_RANDOM` (core only) | `CRYPTO_ESSIV`, `XFRM_AH`, `HW_RANDOM_ARM_SMCCC_TRNG` (see 4.3) |
| P5 | `SUSPEND_SKIP_SYNC` | |
| other parity | `DNOTIFY` (fcntl `F_NOTIFY` API), `ZRAM_BACKEND_LZO` (4.9 zram could use lzo; lz4/zstd were already on) | |

**GKI android16-6.12 check (P3).** GKI enables `CGROUP_NET_PRIO`, `XDP_SOCKETS`, `DM_CRYPT`,
`HW_RANDOM`, `SND_USB_AUDIO`, the USB net drivers (as modules) and the HID set above. It does **not**
enable `NF_TABLES`, `IP_SET`, `IP6_NF_NAT`, `BRIDGE_NETFILTER`, `SYSVIPC` or `CGROUP_DEVICE`. Those
are enabled here for 4.9 parity only: the owner's 4.9 kernel has them and the `droidspaces` container
and Magisk modules run on it. Every netfilter option GKI enables was already on in int16.

### 2.2 Investigated, left off (open)

| Option | Why left off | What it would take |
|---|---|---|
| `RANDOMIZE_BASE` | No seed source on this platform (section 3) | a seed path first |
| `SLUB_CPU_PARTIAL` | Efficiency: default `y` in mainline, GKI and 4.9; off in int16 with no recorded reason. It changes SLUB per-CPU caching (faster alloc/free, a little more memory) | an efficiency trial; then one line |
| `ARM64_VA_BITS_39` | 4.9 and GKI use 39-bit VA (3-level page tables); int16 uses 48 (4-level: one more level per TLB-miss walk, more page-table memory) | changes the kernel VA layout: an efficiency-track decision with a trial |
| `BPF_LSM` | BPF-LSM programs need BTF (`DEBUG_INFO_BTF` + pahole): a large build and Image change; no known consumer on the phone | BTF build first |
| `ECRYPT_FS` | Lineage 23 uses FBE (fscrypt); no known consumer | one line if a consumer appears |
| `GPIO_SYSFS` | deprecated sysfs GPIO ABI; no known consumer | one line |

## 3. KASLR (`RANDOMIZE_BASE`) investigation

**Recommendation: leave it off for now.** Turning it on would build a relocatable-at-runtime kernel
that never randomizes, on both the trial path and a future sboot BOOT image, because nothing hands
the kernel a seed. Real KASLR needs a seed path first (options at the end). Tags: [C] confirmed from
code or binary, [I] inferred.

**4.9.**
- [C] Config: `RANDOMIZE_BASE=y`, `RELOCATABLE=y`; Samsung's `RELOCATABLE_KERNEL` (sboot passes
  PHYS_OFFSET/TEXT_OFFSET in x1/x2 and the kernel relocates itself) is **not set**.
- [C] The only seed source is `/chosen/kaslr-seed` (`arch/arm64/kernel/kaslr.c`
  `get_kaslr_seed()`); with seed 0, `kaslr_early_init()` returns 0 and the kernel stays at
  `KIMAGE_VADDR`. 4.9 has no Samsung KASLR code and nothing consumes a `kaslr_region` bootarg.

**sboot** (N960FXXU9FVG2, `watchdog-research/sdb-analysis.elf`, sha256 09d0dd96...):
- [C] No `kaslr-seed` or `rng-seed` string anywhere. The `/chosen` properties it writes are
  `bootargs`, `linux,initrd-start` and `linux,initrd-end`.
- [C] It has its own scheme: it fetches a random number from the crypto manager over SMC
  (`[CM] get random number`, `KASLR failed to get random number %x` at 0x13ab48) and has a
  ` kaslr_region=0x%x@0x%x` bootarg format at 0x13a4d0 (referenced at 0x8d92c). The trial DTs reserve
  `sboot-kaslr@80001000` (one page), so sboot keeps KASLR data there.
- [I] So 4.9's KASLR most likely never randomizes on this phone. Read-only check for the phone owner
  (root): `ls /proc/device-tree/chosen/` (no `kaslr-seed`), `cat /proc/cmdline` (the
  `kaslr_region=` value), and `_text` in `/proc/kallsyms` with `kptr_restrict=0`: if it is
  `ffffff8008080000` on every boot, 4.9 runs unrandomized.

**6.12.**
- [C] Seed sources (`arch/arm64/kernel/pi/kaslr_early.c`): `/chosen/kaslr-seed`, else `RNDR` if the
  CPU has FEAT_RNG. Cortex-A55 and Exynos M3 (Armv8.2) have no FEAT_RNG.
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

**Seed options, if KASLR is wanted:**
1. Shim: have uniLoader put a `/chosen/kaslr-seed` into the DTB it passes. It needs entropy; the same
   CM SMC sboot uses, or the data sboot leaves in the `sboot-kaslr` page, are candidates (both need
   RE of sboot's `kaslr_region` code first; the TRNG SMC must not disturb the secure world).
2. BOOT image: the same, or a small early-boot kernel patch that derives the seed from sboot's
   `kaslr_region` page.
3. Then: `RANDOMIZE_BASE=y`, check the boot log for the randomized offset, re-check the pstore and
   ramoops paths, and keep `nokaslr` on the trial command line as a fallback.

## 4. Risk notes

### 4.1 Boot memory and image size

Build: `make O=/mnt/ssd/cfgpar-out ARCH=arm64 LLVM=-18` (as int16), rc 0. 73 warnings, all vendor
bcmdhd and identical to int16's base build; no new warning. A re-make compiles nothing. All 30 kbuild
DTBs are byte-identical to int16's, and the daily DTB from `build-dtb.sh` is `40b0a1432365ae9a...`
(integration-16.md section 10): the config does not touch DT.

| | int16 `e98ad47f0` | this branch | delta |
|---|---|---|---|
| Image | 33,677,320 | 35,725,320 | +2,048,000 (+6.1 %) |
| Image.gz | 11,817,083 | 12,650,559 | +833,476 |
| header `image_size` (with BSS) | 35,258,368 | 37,289,984 | +2,031,616 |
| Image sha256 | `403df590acbff8f9...` (int16-out) | `c943cc30566e928d3aff91c957d5267becebcd2a6536131230bbeb09cebc70e9` | |

- Trial path: the shim copies the Image to 0x92000000. The kernel then spans up to about
  0x9439_0000; the next reserved region above 0x92000000 in the trial DTs is 0xa0000000, so about
  190 MB stay free. The loader (shim + embedded Image) at 0x87000000 must end below 0x92000000
  (packer check): +2 MB is far inside that.
- RECOVERY packs grow by about the Image delta. A BOOT image grows by the Image.gz or Image delta,
  depending on what it carries.
- Runtime memory: about 2 MB more kernel text/data. nf_tables, ipset and the USB/HID drivers
  allocate nothing until used.

### 4.2 Suspend (`SUSPEND_SKIP_SYNC`)

- [C] 6.12: `sync_on_suspend_enabled = !IS_ENABLED(CONFIG_SUSPEND_SKIP_SYNC)`
  (`kernel/power/main.c`); `/sys/power/sync_on_suspend` now reads `0`, as 4.9's behaviour. Writing
  `1` restores the sync at runtime without a rebuild.
- Effect: `enter_state()` no longer calls `pm_sleep_fs_sync()` before freezing. 4.9 skipped it too
  (Android 4.9 behaviour): less time and fewer UFS wakes per suspend.
- Durability trade-off: dirty page-cache data is not forced to storage before each suspend. Writeback
  is freezable, so data dirtied shortly before a suspend waits until the next resume; if the phone
  then loses power or crashes while asleep, that data is lost. Anything an app `fsync()`ed is
  unaffected, and sd's device suspend still sends SYNCHRONIZE CACHE, so data that reached the UFS
  device is flushed from its cache. The exposure is the usual writeback window (`vm.dirty_expire_centisecs`).
- Today 6.12 runs UFS read-only (`ufs-write-plan.md`; the guard completes SYNCHRONIZE CACHE
  locally, integration-16.md section 11), so the option changes no durability now. It matters once a
  write-enable stage lands; that stage must keep sd's SYNCHRONIZE CACHE reaching the device.

### 4.3 Netfilter with Android netd and BPF

- netd programs the legacy xtables (`iptables`/`ip6tables`) and eBPF (cgroup skb, tc). Nothing here
  changes those modules; every xtables option netd needs was already on.
- nftables is built in but registers no hooks until a table is created, so it costs nothing until a
  container or tool uses it. Legacy and nft rules coexist on the same hooks and run by priority, as
  on 4.9.
- `BRIDGE_NETFILTER`: once a bridge exists (droidspaces), bridged frames also traverse
  iptables/ip6tables (`net.bridge.bridge-nf-call-*` default 1), so container bridge traffic meets
  netd's FORWARD chains. Same behaviour as 4.9, which has it on. Android itself creates no bridge
  (tethering is routed).
- `SYSVIPC`, `CGROUP_DEVICE`, `CGROUP_NET_PRIO`, `XDP_SOCKETS`: unused by Android; the cgroup-v1
  controllers appear only if someone mounts them (Android's cgroups.json does not).
- AOSP's android-base config has historically listed `SYSVIPC` as must-be-off (VTS kernel-config
  test). The 4.9 daily kernel has `SYSVIPC=y` and `IP6_NF_NAT=y` with Lineage 23 and boots and runs
  normally, so this restores 4.9 behaviour rather than adding a new deviation.

### 4.4 Other side effects reviewed

- `HW_RANDOM_ARM_SMCCC_TRNG` (default with `HW_RANDOM`) binds only to the `smccc_trng` device that
  `drivers/firmware/smccc/smccc.c` registers when the firmware reports the SMCCC TRNG. That probe SMC
  already runs at boot with or without this option, so no new SMC is issued. `HW_RANDOM_EXYNOS`
  (5250/850 TRNG) is set off explicitly, as the other generic Exynos drivers.
- The 9810 TRNG: 4.9 used `HW_RANDOM_EXYNOS_SWD` + `EXYRNG_USE_CRYPTOMANAGER`, an SMC interface
  to the secure-world crypto manager. Not ported (secure-world interface; PARITY-GAPS P4). Porting it
  would mean a small hwrng driver issuing the 4.9 SMC sequence, a TEE-track review of that SMC, and a
  trial. Until then `/dev/hwrng` exists without a device (reads fail with ENODEV); the kernel CRNG is
  unaffected.
- HID drivers apply to Bluetooth HID too (Android's Bluetooth stack feeds HID through `uhid`), so
  they matter as soon as Bluetooth works, not only with OTG host.
- `USB_CONFIGFS_F_MIDI` is a gadget function: it works with the existing gadget path (UsbManager
  "MIDI" mode). All other P2 drivers are host-side and stay idle until OTG host (G-OTG) works.
- LED class: `/sys/class/leds` appears and holds only LEDs registered by input/HID devices. The
  phone's own notification LED is still unported (integration-15.md, owner decision).

## 5. Classification of all 837 options

Classes: **enabled** (real gap, closed here); **renamed/replaced** (the 6.12 equivalent is named);
**intentionally off** (citation); **open** (real gap left off, section 2.2); **debug**
(instrumentation, not a user feature); **P1 multimedia**; **obsolete/n.a.** (removed upstream,
other architecture/SoC, build-only, or selected automatically); **Samsung-only/hardware track**
(out-of-tree Samsung driver; the track that owns it).

The machine-readable list (symbol, 4.9 value, int16 state, class, note) was generated by
`classify.py` from `gap-raw.tsv` (both in `/mnt/ssd/cfgpar-tools/` on gekko).

| Class | Count |
|---|---|
| enabled | 146 |
| renamed/replaced | 94 |
| intentionally off | 43 |
| open (left off) | 6 |
| debug | 24 |
| P1 multimedia | 21 |
| obsolete/n.a. | 136 |
| Samsung-only/hardware track | 367 |
| **total** | **837** |

### enabled (146)

| Symbol | 4.9 | int16 | Note |
|---|---|---|---|
| `BRIDGE_NETFILTER` | y | off | P3 |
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
| `NF_LOG_IPV4` | y | off | P3 |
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
| `SUSPEND_SKIP_SYNC` | y | off | P5 |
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

### renamed/replaced (94)

| Reason / replacement | Symbols |
|---|---|
| replaced by the crownlte 6.12 drivers (EXYNOS_ACPM, ACPM cpufreq/devfreq, cpuidle-exynos9810, S2MPS18/S2DOS05) | `ARCH_EXYNOS9`, `ARM64_EXYNOS_CPUIDLE`, `ARM_EXYNOS9810_BUS_DEVFREQ`, `ARM_EXYNOS_ACME`, `ARM_EXYNOS_DEVFREQ`, `ARM_EXYNOS_UFC`, `DEVFREQ_GOV_SIMPLE_INTERACTIVE`, `DTS_9810_CROWN`, `EXYNOS9810_ACPM`, `EXYNOS_ACPM_MFD`, `EXYNOS_ACPM_S2D`, `REGULATOR_S2DOS05`, `SOC_EXYNOS9810_EVT1` |
| merged into NF_CONNTRACK / NF_NAT / NF_NAT_MASQUERADE / NF_LOG_SYSLOG (on) | `NF_CONNTRACK_IPV4`, `NF_CONNTRACK_IPV6`, `NF_LOG_COMMON`, `NF_NAT_IPV4`, `NF_NAT_IPV6`, `NF_NAT_MASQUERADE_IPV4`, `NF_NAT_MASQUERADE_IPV6`, `NF_NAT_NEEDED`, `NF_NAT_PROTO_DCCP`, `NF_NAT_PROTO_GRE`, `NF_NAT_PROTO_SCTP`, `NF_NAT_PROTO_UDPLITE` |
| merged into NF_TABLES core / NFT_NAT / NFT_MASQ / NFT_REDIR (enabled here) | `NFT_CHAIN_NAT_IPV4`, `NFT_CHAIN_NAT_IPV6`, `NFT_CHAIN_ROUTE_IPV4`, `NFT_COUNTER`, `NFT_EXTHDR`, `NFT_MASQ_IPV4`, `NFT_MASQ_IPV6`, `NFT_META`, `NFT_REDIR_IPV4`, `NFT_REDIR_IPV6`, `NFT_SET_HASH`, `NFT_SET_RBTREE` |
| Android gadget: ANDROID_USB_CONFIGFS_UEVENT / ANDROID_USB_CONFIGFS_F_ACC (on); MTP/PTP run in userspace over FunctionFS | `USB_CONFIGFS_F_ACC`, `USB_CONFIGFS_F_MTP`, `USB_CONFIGFS_F_PTP`, `USB_CONFIGFS_UEVENT`, `USB_F_ACC`, `USB_F_MTP`, `USB_F_PTP`, `USB_G_ANDROID` |
| Samsung sdFAT replaced by upstream EXFAT_FS/VFAT_FS (see open questions) | `SDFAT_ALIGNED_MPAGE_WRITE`, `SDFAT_DELAYED_META_DIRTY`, `SDFAT_FS`, `SDFAT_STATISTICS`, `SDFAT_SUPPORT_STLOG`, `SDFAT_UEVENT`, `SDFAT_USE_FOR_EXFAT`, `SDFAT_VIRTUAL_XATTR` |
| Samsung EMS/schedtune replaced by upstream EAS + uclamp | `DEFAULT_USE_ENERGY_AWARE`, `FREQVAR_TUNE`, `PELT_UTIL_HALFLIFE_16`, `SCHED_EMS`, `SCHED_TUNE`, `SCHED_USE_FLUID_RT`, `SIMPLIFIED_ENERGY_MODEL` |
| ION replaced by DMA-BUF heaps (DMABUF_HEAPS_SYSTEM/CMA on; libion_exynos prefers /dev/dma_heap) | `HPA`, `ION`, `ION_EXYNOS`, `ION_EXYNOS_STAT_LOG`, `ION_RBIN_HEAP`, `RBIN` |
| IPsec modes are built into XFRM since 5.2 | `INET6_XFRM_MODE_BEET`, `INET6_XFRM_MODE_TRANSPORT`, `INET6_XFRM_MODE_TUNNEL`, `INET_XFRM_MODE_TRANSPORT`, `INET_XFRM_MODE_TUNNEL` |
| legacy I/O schedulers removed in 5.0; blk-mq schedulers are used | `CFQ_GROUP_IOSCHED`, `DEFAULT_CFQ`, `IOSCHED_CFQ`, `IOSCHED_NOOP` |
| replaced by MFD_S2MPS18_ACPM / RTC_DRV_S2MPS18_ACPM (PMIC over ACPM) | `MFD_S2MPS18`, `MFD_SEC_CORE`, `REGULATOR_S2MPS18`, `RTC_DRV_S2MPS18` |
| fscrypt replaced per-fs encryption: FS_ENCRYPTION (on) | `EXT4_ENCRYPTION`, `EXT4_FS_ENCRYPTION`, `F2FS_FS_ENCRYPTION` |
| replaced by the hardware watchdog S3C2410_WATCHDOG (guarded 9810 variant) | `HAVE_S3C2410_WATCHDOG`, `S3C2410_SHUTDOWN_REBOOT`, `SOFT_WATCHDOG` |
| renamed: CC_STACKPROTECTOR* -> STACKPROTECTOR* (on) | `CC_STACKPROTECTOR`, `CC_STACKPROTECTOR_STRONG` |
| Android wakelocks: PM_WAKELOCKS (on) | `WAKELOCK` |
| EROFS uses the generic LZ4 decompressor | `EROFS_FS_ARMV8_ACCELERATED_LZ4` |
| NO_HZ is a compat alias; NO_HZ_IDLE is on | `NO_HZ` |
| replaced by EXYNOS9810_ACPM_TMU; generic driver kept off (crownlte_android.fragment) | `EXYNOS_THERMAL` |
| replaced by PSTORE_COMPRESS | `PSTORE_ZLIB_COMPRESS` |
| replaced by SCSI_UFS_EXYNOS9810 (generic driver off: crownlte_android.fragment) | `SCSI_UFS_EXYNOS` |
| zram selects algorithms with ZRAM_BACKEND_* in 6.12: ZRAM_BACKEND_LZO enabled here (lz4, zstd already on) | `CRYPTO_LZO` |

### intentionally off (43)

| Symbol | 4.9 | int16 | Note |
|---|---|---|---|
| `ARM64_MODULE_CMODEL_LARGE` | y | not in 6.12 | android-config.txt (built-in only, MODULES off) |
| `ARM64_MODULE_PLTS` | y | not in 6.12 | android-config.txt (built-in only, MODULES off) |
| `ARM_ARCH_TIMER_EVTSTREAM` | y | off | efficiency-1.md (WFE event stream only, no idle effect) |
| `ARM_PMU` | y | off | crownlte_android.fragment (would bind the cortex-a55/mongoose PMU nodes); means no hardware counters for simpleperf |
| `ASHMEM` | y | absent (deps unmet) | android-config.txt: ASHMEM depends on RUST in this ACK; Lineage 23 uses memfd |
| `BOOTPARAM_SOFTLOCKUP_PANIC` | y | off | integration-7.md (soft lockups are reported only) |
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
| `PCIEASPM` | y | off | integration-6.md (PCIe = PCIE_EXYNOS9810 for Wi-Fi; port services forced off) |
| `PCIEASPM_DEFAULT` | y | absent (deps unmet) | integration-6.md (PCIe = PCIE_EXYNOS9810 for Wi-Fi; port services forced off) |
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
| Android audio_source gadget removed from ACK (UAC2 replaces it) | `USB_CONFIGFS_F_AUDIO_SRC`, `USB_F_AUDIO_SRC` |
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
