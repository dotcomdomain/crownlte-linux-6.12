# crownlte integration 17: config parity, UFS query guard, MM0a survey (default n)

Branch `crownlte-integration-17` from int16 `e98ad47f0` (the int16 tip, including the S25 host-hold
fix that no int16 pack contains), worktree `/mnt/ssd/int17` on gekko, build directory
`/mnt/ssd/int17-out`, tools and logs in `/mnt/ssd/int17-tools`. **Build only; nothing here has run on
the phone.** No pack was made.

Integration 17 merges three approved branches:
- `crownlte-config-parity` `e2e6c1292` (config `46362bd61`; `config-parity.md`, `ufs-write-plan.md`);
- `crownlte-ufs-query-guard` `6f98cf1a5` (kernel code as of `19b844229`; `ufs-query-guard.md`);
- `crownlte-mm0a-survey` `d6f4ad40e` (`mm0a-survey.md`). `CONFIG_EXYNOS9810_PD_SURVEY` is **off** in
  the int17 daily config: the survey is a trial-only diagnostic. The pack branch `crownlte-mm0a-pack`
  is **not** merged.

## 1. Commits

| Commit | Area | Subject |
|---|---|---|
| `0037deb62` | merge | Merge branch 'crownlte-config-parity' into crownlte-integration-17 (6 commits, `6fa7e0ca9`..`e2e6c1292`) |
| `d49756194` | merge | Merge branch 'crownlte-ufs-query-guard' into crownlte-integration-17 (9 commits, `52cf5131c`..`6f98cf1a5`) |
| `3f509e7fa` | merge | Merge branch 'crownlte-mm0a-survey' into crownlte-integration-17 (19 commits, `fb97d5df9`..`d6f4ad40e`) |
| `2d99509aa` | config | arm64: configs: crownlte: int17: EXYNOS9810_PD_SURVEY explicitly off |
| (this file) | docs | Documentation: crownlte: integration-17.md |

The Image and DTBs of sections 4-5 are built from `2d99509aa`. This file is documentation only.

## 2. Merge ledger

All three branches fork at `e98ad47f0` (merge base = the int16 tip for each). Merges are `--no-ff`
merge commits in the order above; no rebase, and the source branches are unchanged.

**Conflicts: none.** The three branches change disjoint file sets (config-parity 4 files, UFS guard
11, MM0a 71; no file in two sets), so no textual conflict was possible, and git reported none. After
the merges there are 0 conflict markers in the changed text files, and the tree is clean. The merged
tree against int16 (with `2d99509aa`): 86 files, +9197/-126.

Semantic overlaps checked:
- **Documentation/crownlte:** each branch adds its own file; config-parity also edits
  `ufs-write-plan.md`, which neither other branch touches.
- **Config fragments:** only config-parity changes `crownlte-int14.config` and adds
  `crownlte_parity.fragment`. The UFS guard adds no Kconfig symbol (help text only in
  `drivers/ufs/host/Kconfig`). MM0a adds `EXYNOS9810_PD_SURVEY` (`default n`) to
  `drivers/soc/samsung/Kconfig`.
- **MM0a and the guard:** `mm0a-survey.md` says the survey commits go onto the query-guard branch before
  packing. int17 contains both, but the int17 daily build has the survey off, so it is not an MM0a pack
  build. An MM0a trial still comes from `crownlte-mm0a-pack`.

## 3. Config

`arch/arm64/configs/crownlte-int14.config` (the config int16 builds with) is config-parity's
`46362bd61` file plus one line from `2d99509aa`:

- olddefconfig on the merged file added only `# CONFIG_EXYNOS9810_PD_SURVEY is not set` (the new MM0a
  symbol). `2d99509aa` records that line, so the committed config is again identical to its olddefconfig
  output, as for int16.
- `.config` sha256 `a632f0b57373715ce9ec40eab93b0033467855e64118a43474cf0e5666be7c60`
  (int16: `31502178e7cbac46...`).

**Parity options landed.** All 137 option lines of `crownlte_parity.fragment` (136 `=y`, one
`# CONFIG_HW_RANDOM_EXYNOS is not set`) are found verbatim in the int17 `.config`. Every option
listed in `config-parity.md` 2.1, including the "pulled in by Kconfig" column, is `=y`
(`IP_SET_MAX=256`). The 2.2/2.3 decisions hold: `SUSPEND_SKIP_SYNC`, `BRIDGE_NETFILTER`,
`NF_LOG_IPV4`, `NF_CONNTRACK_BRIDGE`, `RANDOMIZE_BASE`, `SLUB_CPU_PARTIAL`, `ARM64_VA_BITS_39`,
`BPF_LSM`, `ECRYPT_FS`, `GPIO_SYSFS` are off; `MODULES` stays off; `NF_LOG_SYSLOG` stays on.

**Survey off; guard state as int16.** `# CONFIG_EXYNOS9810_PD_SURVEY is not set`.
`SCSI_UFS_CROWNLTE_DIAGNOSTIC_RO=y`, `SCSI_UFS_BSG` off (both as int16).

**int16 `.config` vs int17 `.config`** (`scripts/diffconfig`, 415 lines,
`/mnt/ssd/int17-tools/diffconfig.txt`):

| Kind | Count | Reason |
|---|---|---|
| removed, or `y` -> `n`/`m` | **0** | nothing int16 had on was lost |
| `n` -> `y` (explicit `is not set` in int16) | 83 | 80 parity fragment + 3 Kconfig-selected (`PHYLIB`, `MDIO_DEVICE`, `CRYPTO_ESSIV`) |
| new symbol `=y` | 81 | 56 parity fragment + 25 Kconfig-selected |
| other value changes | 0 | |
| new symbol `=256` | 1 | `IP_SET_MAX` (default of `IP_SET`) |
| new symbol `is not set` | 250 | newly visible, all off |

- The 164 newly-on options = the 136 `=y` fragment lines + 28 selected or defaulted by Kconfig:
  `SND_HWDEP SND_RAWMIDI MII PHYLIB PHYLINK MDIO_BUS MDIO_DEVICE MDIO_DEVRES FIXED_PHY SWPHY OF_MDIO
  FWNODE_MDIO AX88796B_PHY USB_RTL8153_ECM NET_SELFTESTS PHYLIB_LEDS USB_F_MIDI RFKILL_LEDS
  SYSVIPC_SYSCTL SYSVIPC_COMPAT NFT_REJECT_INET NFT_REJECT_IPV4 NFT_REJECT_IPV6
  NETFILTER_FAMILY_BRIDGE CRYPTO_ESSIV CRYPTO_TWOFISH_COMMON XFRM_AH HW_RANDOM_ARM_SMCCC_TRNG`.
  All are in config-parity 2.1's "pulled in" column except three: `MDIO_DEVICE` and `MDIO_DEVRES`
  (selected by `PHYLIB`, `drivers/net/phy/Kconfig:19-20`) and `CRYPTO_TWOFISH_COMMON` (selected by
  `CRYPTO_TWOFISH`, `crypto/Kconfig:619`).
- The 250 `is not set` lines are symbols that become visible under a menu the fragment turned on (or,
  for the last one, the MM0a merge), and they stay off:
  - 65 LED drivers and triggers (`LEDS_*`, `LED_TRIGGER_PHY`, the USB/HID/xt LED triggers,
    `BACKLIGHT_LED`) under `NEW_LEDS`/`LEDS_CLASS`;
  - 66 PHY and MDIO drivers and `SFP` under `PHYLIB`/`MDIO_BUS`;
  - 37 netfilter options (`NFT_*`, `NF_*`, `NETFILTER_*`, the `IP_SET_*` set types, `IP6_NF_TARGET_NPT`,
    `NET_EMATCH_IPSET`) under `NF_TABLES`/`IP_SET`/`IP6_NF_NAT`;
  - 28 `JOYSTICK_*` under `INPUT_JOYSTICK`;
  - 23 USB options: the `USB_NET_*` and other usbnet minidrivers under `USB_USBNET`, and
    `USB_CHAOSKEY` under `HW_RANDOM`;
  - 17 `HID_*` and `*_FF` sub-options (and `INPUT_IMS_PCU`);
  - 6 `HW_RANDOM_*` under `HW_RANDOM`;
  - 8 others: `ZRAM_DEF_COMP_LZO`/`LZORLE` (the choice is visible once `ZRAM_BACKEND_LZO` is on; the
    default compressor is unchanged), `SND_USB_AUDIO_MIDI_V2`, `KEYBOARD_TM2_TOUCHKEY`,
    `KEYBOARD_LM8323`, `TOUCHSCREEN_STMFTS`, `PCI_NPEM` (visible once `LEDS_CLASS` is on), and
    `EXYNOS9810_PD_SURVEY`.

  The full list is `newn.txt` in `/mnt/ssd/int17-tools`.

So the config difference is exactly config-parity's, plus the survey symbol, which is off.

## 4. Build

- `make -j4 O=/mnt/ssd/int17-out ARCH=arm64 LLVM=-18` (clang/LLD 18.1.3) from `crownlte-int14.config`,
  as int16. Full build from an empty directory: rc 0.
- 73 warnings, all vendor bcmdhd (`drivers/net/wireless/bcmdhd_101_16`), the same count as int16's
  base build. No new warning.
- W=1 on `drivers/ufs/core/ufshcd.o` and `ufs-sysfs.o` (the merged C files that are built): 0 warnings.
  `exynos9810-pd-survey.c` is not built (survey off).
- After the W=1 objects were rebuilt with normal flags, a re-make compiles nothing. The config is
  unchanged by the build.
- **Image** `2752608dfc1c358f85a0761680f556488732ba50d871c680f46db51b8d7ec427`, 35,725,320 bytes.
  Header `image_size` 0x02390000.
  - Both equal config-parity's build (`config-parity.md` 4.1): the UFS guard code did not cross a
    section alignment boundary.
  - int16's Image is 33,677,320 bytes (0x021a0000).
  - The fixed-address clearance and packing estimate of config-parity 4.1 therefore apply unchanged.
- **Image.gz** `4ef1ceb4b38663a87364bf364eed08ac7dc8666079714055d24a03d559ebc4c8`.
- The Image hash depends on the link time stamp (`init/version-timestamp.o`); a relink gives a new
  hash.
- Content checks on the Image:
  - the embedded IKCONFIG equals `.config`;
  - the guard marker `ufs diag guard: refused query: function` is present (1);
  - the survey marker `mmpd-survey: pmu-target ok node=` is absent (0);
  - System.map has no survey symbol (`mmpd_subsys_init`/`mmpd_late_init` absent; the two `mmpd`
    matches are ext4's `kmmpd` and `ext4_stop_mmpd`).

## 5. DTBs

Built with `build-dtb.sh` (`KSRC=/mnt/ssd/int17`, `KO=/mnt/ssd/int17-out`) into
`/mnt/ssd/int17-tools/dtb`. Each log has 33 dtc warnings (`clocks_property` and similar). For the
five int16 DTBs that is int16's count; for the daily and sleepu DTBs the warning text was compared and
is identical.

| DTB | sha256 | Compared with |
|---|---|---|
| `exynos9810-crownlte-int14` (daily) | `40b0a1432365ae9a797255d87f365f51d0a02cdf98ce9f4a11a67aabac2dcc23` | int16 `dtb-r4` and `dtb-fw`: identical (integration-16.md section 10) |
| `romram-v23a-int16-sleepu` | `09d59e45e192a3a19785983a8973ef1400df29e8f57883511118f551697c605e` | int16 `dtb-r4`: identical (r4's, the DTB of the r12 pack) |
| `romram-v23a-int16-chg` | `7a1341a2470fa29a613db15a7b7dcf0d6c672387d20bcbe8368477d815f4fd9c` | int16 `dtb-r4`, `dtb-fw`: identical |
| `romram-v23a-int16-gates` | `e4a185d515611d0c68e15994a27712f3f438c0f8c96fd09e2cb0c4496d9bdbab` | int16 `dtb-r4`, `dtb-fw`: identical |
| `romram-v23a-int16-poweroff` | `0648f88eea21020371498b2222a22f006109d2049c54dda0ecbeaf341e883e5e` | int16 `dtb-r4`, `dtb-fw`: identical |
| `romram-v23a-int16-mm0a` (trial) | `3aeba28fa6e2299dd018d5da1504c4490723ac9564c6ea8d24a3e70c85780491` | the committed `mm0a-fixtures/*.dtb.xz`: identical |
| `romram-v23a-int16-mm0a-ref` | `227286c65305eb3864ecc4c1f55a3dc4e2428da614b1023fadb94bec29ac3e27` | the committed fixture: identical |

- None of the merges touches an existing DTS. The daily DTB is int16's, byte for byte.
- Only the MM0a trial DTB has a `crownlte,exynos9810-pd-survey` node. With int17's Image (survey off)
  that node binds to nothing.
- The daily DTB still carries `crownlte,read-only-diagnostic` on the UFS node, as in int16. So the
  query guard is active with the daily DTB too (`ufs-query-guard.md` section 5).

## 6. Host tests

Logs in `/mnt/ssd/int17-tools/t`, run from `/mnt/ssd/int17`. All PASS.

| Suite | Result |
|---|---|
| `ufs-query-guard-test.sh` | PASS: 268,501,009 checks, 0 failures, 5 allowed writes, 12,288 allowed reads; mutants 5/5 killed |
| `ufs-ro-guard-test.sh` | PASS: 3,101,876 checks, 0 failures |
| `ufs-devcmd-failstop-model.py` | PASS: 10,325 states, 0 violations; 6/6 mutants hit their intended property (noreread P2, nopanic P4, noclaim P3, split P3, stalestop P2, earlyreturn P7) |
| `mm0a-survey-test.sh` (see below) | PASS |

`mm0a-survey-test.sh` was run with `MM0A_DTC=/mnt/ssd/int17-out/scripts/dtc/dtc` and
`MM0A_BUILD_DIR` set to a nonexistent directory. Results:
- forbidden-call grep: empty;
- regmap/syscon call set as required;
- driver harness: 20 scenarios, 0 failed checks; longest line 455 bytes;
- `mm0a-eval-test.py`: 138 cases (83 synthetic, 55 fixture/real), 0 bad;
- 64 MiB bounded-parsing cases: FAIL and INCONCLUSIVE as expected, no MemoryError;
- `mm0a-eval-fuzz.py`: 4000 cases, 0 violations;
- the committed trial DTB: PARTIAL (no pack inputs), as expected; Sol's mutated DTBs: FAIL as
  expected;
- `mm0a-dt-check-test.py`: 50 cases, 0 bad.

The "real record" stage (`mm0a-build-record.py` on a build directory, then the pack check) was skipped
on purpose: the pack check requires `CONFIG_EXYNOS9810_PD_SURVEY=y`, which the int17 daily build
deliberately does not have. The default (`/mnt/ssd/mm0a-out`) would instead have mixed int17's tree
with the mm0a branch's build.

**Not run, with the reason:**
- **config-parity:** it has no check script. Its build-only claims are checked in sections 3-4 (every
  fragment line, the Kconfig-selected options, Image size and header). Its acceptance checks A1-A12
  (`config-parity.md` section 5) are runtime checks; none can run in a build-only task.
- **int16's suite** (`/mnt/ssd/int16-tools/tests-i16.sh`): not rerun. No test or checker in it reads a
  file the merges changed. The changed code files are the config and fragment,
  `drivers/soc/samsung/{Kconfig,Makefile,exynos9810-pd-survey.c}`,
  `drivers/ufs/core/{ufshcd.c,ufshcd-priv.h,ufshcd-readonly.h,ufs-sysfs.c}`,
  `drivers/ufs/host/Kconfig` and `include/ufs/ufshcd.h`. The only test files that reference them are
  the merged branches' own suites above and `ufs-ro-guard-test`, which ran. int16's DTB checkers
  (`i16check.py`, `sucheck.py`) check DTBs that are byte-identical here (section 5). So the int16
  results (integration-16.md sections 6 and 19) carry over.
- **checkpatch:** not run, as for int16 (its build procedure does not include it).

## 7. What is NOT tested on hardware

Nothing in int17 has run on the phone. In particular:
- The int17 Image has never booted. That includes the +2 MB parity kernel at the RECOVERY load
  address; the clearance in config-parity 4.1 is computed, not run.
- **Config parity:** none of acceptance checks A1-A12 has run (Magisk, Zygisk, container, suspend,
  zram, USB accessories, MIDI, netfilter). DB-mode checks stay BLOCKED on W5 (`ufs-write-plan.md`).
- **UFS query guard:** never run. The boot self-test PASS line, the absence of `refused` lines on boot,
  suspend and resume, the absence of the fail-stop emergency line `ufs diag: device-management slot`
  (emitted on the panic path separately from `refused`, `ufshcd.c:3160`), and `specification_version`
  0x0210 are unchecked (`ufs-query-guard.md` 13, "Before the first trial"). The fail-stop panic path is
  model-checked only.
- **MM0a:** off in this build; never run anywhere. Its trial needs the `crownlte-mm0a-pack` build with
  the survey on.
- **S25** (`e98ad47f0`, the host-hold poll fix) is already in int16's last Image (`403df590`, int16
  section 19); the r12 sleep pack predates it, so no pack with S25 has run on the phone yet. Still unrun.
  (Corrected after Sol int17 review R1; the first version of this section said int17 was the first
  Image with S25.)

## 8. Open points

- **Pack:** no int17 pack exists. The first trial of this Image needs a pack, a run-sheet entry, and
  the checks of section 7.
- **MM0a:** `mm0a-survey.md` assumes the pack is built from the query-guard branch plus the survey.
  int17 now holds both. If a later MM0a trial is to be built from int17, it needs a separate trial
  config with the survey on, and the MM0a build record and pins redone for that tree. The daily config
  keeps it off.
