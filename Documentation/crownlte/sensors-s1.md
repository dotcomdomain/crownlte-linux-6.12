# crownlte sensor hub stage S1: SPI, power, handshake, ROM-side identification

Branch `crownlte-sensors-s1`, from `crownlte-integration-7` b4ed32146. Build only: nothing here
has run on the phone yet. Design: `roadmap/sensors-design.md` (sections 5 S1, 6, 7).

S1 proves that the BCM47752 sensor hub's bus, pins, power and chip work, using only the
transactions the 4.9 stack performs **before** the RAM patch download. Afterwards it leaves the
chip as it found it (unpowered). S1 has no lhd path, no `/dev/ttyBCM`, no `/dev/bbd_*`, no RAM
patch, no stream-mode SSI frame and no IIO. Section 6 of the design (6.12 never updates the hub
firmware) holds by construction: S1 has no code that could send the chip anything other than an
indirect register **read** (section 6 below).

## 1. Commits

| Commit | Design section 7 | What |
|---|---|---|
| `soc: samsung: crownlte minimal sec device class` | 1 | class `sec`, `crownlte_sec_device_create()` with attribute groups |
| `mfd/acpm: exact LDO37 rail policy for the BCM47752 hub` | 2 | `shub_rail` in the sealed ACPM write policy (DT `samsung,shub-rail-update`) |
| `spi: s3c64xx: exynos9810 compatible` | 3 | `samsung,exynos9810-spi`, using the Exynos850 port config |
| `gps: crownlte GPS_PWR_EN (nSTANDBY) for 6.12` | 4 | gpg0-2 driven 0 at probe; `/sys/class/sec/gps/GPS_PWR_EN/value` (read-only in S1) |
| `sensorhub: S1 SSI transport subset and hard guards` | the transport-only subset of 6, plus 7 (G1, G4, G5) | 4.9 `bcm_reg32Iread()` and hello/bye only, frame allowlist, build-time guard |
| `sensorhub: S1 self-test and ROM-RAM DTB` | 9 | `crownlte_shub_selftest.c`, `exynos9810-crownlte-romram-shub-s1.dtsi`, the trial DTS |
| `arm64: configs: crownlte-shub-s1.config` | 3 | int7 config + `crownlte_shub_s1.fragment` |
| `Documentation: crownlte sensor hub S1` | 10 (S1 part) | this file |

Not in S1, as section 7 says (S2): the verbatim 4.9 import (5), the 6.12 adaptation of SSP and
BBD (6), the kernel file I/O removal (7, G7), the IIO legacy layout (8), G2/G3 (they protect
`/dev/bbd_patch`, which does not exist here), and S1b (ROM GetVersion RPC, a stream frame).
None of the S2 pieces were needed for S1 to compile, so none were prepared.

## 2. What is armed

The DTB is `exynos9810-crownlte-romram-v23a-int7-shub-s1`, which is the int7 DTB with these
differences (checked dtb -> dts against a fresh int7 build, which reproduces 55c7e4ef byte for byte):

1. `/model` string.
2. `/aliases`: + `spi20 = "/spi@13ac0000"`.
3. `/s2mps18-pmic`: + `samsung,shub-rail-update` (the W1 gate).
4. + pin groups: CHUB `shub-spi-bus-pins` (gph0-0/1 func 2), `shub-spi-miso-pins` (gph0-2
   func 2, pull-down), `ssp-mcu-resp-pins` (gph0-4 in), `ssp-mcu-req-pins` (gph0-5 out); ALIVE
   `ssp-host-req-pins` (gpa1-7 EINT, pull-down); PERIC0 `ssp-gps-pwr-en-pins` (gpg0-2 out,
   pull-down). All values are the 4.9 ones (DTS49 423-449, 801-840, 2644-2652).
5. + `/soc@0/syscon@13a13000` (CHUB sysreg, USI_CHUB00 SW_CONF; 4.9 `usi@13A13000`).
6. + `/usi@13ac00c0` (USIv2 wrapper, mode SPI, clocks GATE_USI_CHUB00 86 / CHUB_USI00 89; no
   `samsung,clkreq-on`, because 4.9 never wrote USI_OPTION).
7. + `/spi@13ac0000` (`samsung,exynos9810-spi`, SPI 104, PIO, `cs-gpios` gph0-3 active low) with
   `sensorhub@0` (`ssp,BCM4773`, mode 3, 25 MHz, MCU_REQ/MCU_RESP/HOST_REQ GPIOs,
   `samsung,shub-selftest-only`, `samsung,shub-selftest-ms = <112000>`,
   `samsung,acpm-shub-power`, the 4.9 position/mag values for S2).
8. + `/gps` (`samsung,exynos54xx-bcm4753`, gpg0-2; no `samsung,gps-pwr-en-user-write`).
9. `/soc@0/cpuidle@14070000`: - `samsung,c2-boot-cpus`, - `samsung,c2-arm-delay-ms`,
   - `samsung,c2-quarantine-trial-token`. `memory-region` (the record page 0xff607000) stays.

**C2 is not armed.** The cpuidle driver still reads the quarantine record at probe (and counts
the boot), but no session is ever opened. A crash, watchdog reset or battery pull during this
trial therefore cannot leave the record UNCLEAN. Every other int7 behaviour is unchanged:
display, GPU, touch, Wi-Fi (HAL), BT (no-power self-test at 40 s) and the int7 self-tests at
95-109 s.

Placement: `spi@13ac0000` and `usi@13ac00c0` are root-level siblings. This puts the controller at
`/sys/devices/platform/13ac0000.spi/spi_master/spi20/spi20.0`, the path that the vendor
ueventd.rc and SELinux contexts use for the hub IIO devices in S2. exynos-usi (drivers/soc) links,
and so probes, before spi-s3c64xx (drivers/spi). The self-test still refuses to run unless SW_CONF
reads SPI and USI_CON is out of reset.

## 3. Every hardware write and its gate

Anything not listed is a read.

| When | Write | Value | Gate / why it is safe |
|---|---|---|---|
| boot (exynos-usi probe) | CHUB sysreg 0x13a13000 SW_CONF | bits 2:0 = SPI (0x2) | DT node only. The 4.9 USI driver wrote the same value (`usi_v2_mode = "spi"`) |
| boot (exynos-usi probe) | USI_CHUB00 USI_CON 0x13ac00c4 | reset bit cleared | as 4.9 `spi-s3c64xx.c:151-154` |
| boot (spi-s3c64xx probe and setup) | SPI controller registers 0x13ac0000.. | init (CS_REG, INT_EN, MODE_CFG, PACKET_CNT, SWAP_CFG = 0, pending clear) | normal controller init. 4.9 wrote the same block at probe |
| boot (pinctrl) | the 6 pin groups of section 2 | 4.9 values | as 4.9 boot |
| boot (spi core) | gph0-3 (CS) | GPIO output, inactive (high) | as 4.9 `gpio_request_one(cs, GPIOF_OUT_INIT_HIGH)` |
| boot (hub probe) | gph0-5 MCU_REQ | output 0 | as 4.9 `bcm_spi_probe` |
| boot (gps probe) | gpg0-2 GPS_PWR_EN | output 0 (standby) | as 4.9 `gps_bcm47531_init` |
| 112 s, W1 | S2MPS18 L37CTRL 0x6e (LDO37, vdd_mcu_1p8) | bits 7:6 := 0b11, 0x2c -> 0xec | owner-approved exact-rail policy (2026-11-14). Three gates: DT `samsung,acpm-shub-power` on the hub node; the S2MPS18 policy sealed with `shub_rail=1` (`samsung,shub-rail-update`); the transport refuses any request that is not type 1 / reg 0x6e / mask 0xc0 / value 0xc0 or 0x00. Before sending it reads 0x6e and refuses unless vsel = 0x2c (1.8 V, the 4.9 value) and the mode is 0b00/0b11. It refuses the 5th and later "on" per boot. It reads back afterwards and returns -EIO unless 0x6e == 0x2c \| value. The firmware RMW cannot touch bits 5:0. The self-test additionally runs only when the pre-dump reads exactly 0x2c |
| 112 s, W2 | gpg0-2 GPS_PWR_EN | 1 (nSTANDBY released) | only after W1 succeeded, and only by the in-kernel claimant (`crownlte_gps_pwr_en_claim`, which is refused while userspace may write) |
| 112 s | SSI: 16 x (8-byte debug command frame + 12-byte debug read frame) | `80 24 05 <addr LE> 02` and `a0 00..00` | the 4.9 `bcm_reg32Iread()` that every ttyBCM open runs. It loads the HSI indirect-access register with "AHB **read** of <addr>". Allowlist: only these two frame shapes, and only the 16 addresses 0x40104040-4c, -60-6c, -90-9c, -a0-ac. Anything else gets WARN_ON_ONCE + -EPERM |
| 112 s | gph0-5 MCU_REQ | 1, re-pulse every 20 ms, then 0 | 4.9 `bcm477x_hello()` / `bcm477x_bye()` |
| 112 s, power down (always, if W1/W2 were attempted) | MCU_REQ, GPS_PWR_EN, L37CTRL | 0, 0, bits 7:6 := 0b00 (0xec -> 0x2c) | the same exact-rail policy (off needs no on-count). One retry after 10 ms. Read back and log |

The PMIC sees exactly two requests per boot (on, off) unless the off fails and is retried. No
other PMIC register, no voltage and no other rail is written. The int7 PMIC writes (RTC read
latch, G3D rail, touch rails) are unchanged.

### The LDO37 "on" value: 0xec, not the design's 0x6c

The design (section 1.4) derived `0x6C` (enable bits 01) and flagged it as unverified. That value
uses the wrong enum. `drivers/regulator/s2mps18.c` includes `include/linux/mfd/samsung/s2mps18.h`,
whose `enum sec_opmode` is `OFF 0, SUSPEND 1, LOWPOWER 2, ON 3` (not the core.h order). The
4.9 DT `regulator-initial-mode = <3>` is `SEC_OPMODE_ON`, `s2mps18_of_map_mode(3)` returns 0x3,
`s2m_set_mode()` stores `0x3 << 6`, and `s2m_enable()` writes it under mask 0xc0. So LDO37 on is
**0xec**. The same chain gives the touch LDO43 value 0xc0 (initial-mode 3), which is
hardware-proven, and the touch LDO35 value 0x80 (initial-mode 2 = SEC_OPMODE_MIF). The vsel
check is exactly what the owner approved: `L37CTRL & 0x3f == 0x2c` (1.8 V, as 4.9 `min = max =
1800000`).

## 4. Self-test sequence and PASS lines

The one-shot work runs at 112 s uptime (system_long_wq), after the int7 self-tests (104-109 s).
Any failure jumps to the power down. Log tag `shub selftest:`.

1. Claim GPS_PWR_EN.
2. **Pre-dump (read only)**: SW_CONF (regmap), USI_CON/USI_OPTION (read under the SPI controller's
   runtime PM, so the USI clocks are on), L37CTRL over ACPM, the levels of GPS_PWR_EN, MCU_REQ,
   MCU_RESP and HOST_REQ, the CHUB_USI00 rate, and the ACPM shub policy. Abort unless SW_CONF =
   SPI, USI_CON is out of reset, L37CTRL == 0x2c exactly, GPS_PWR_EN == 0, the node has
   `samsung,acpm-shub-power` and the policy allows `shub_rail`.
3. W1: LDO37 on, then `msleep(20)` (4.9 `set_mcu_power`).
4. W2: GPS_PWR_EN := 1, 120 us (lhd `ClearNstdbyPin() delay: 120us`), then 50 ms settle.
5. The 4.9 `bcm_spi_open()` register dump (4.9 does it before any hello): HSI_CTRL, RNGDMA_RX,
   RNGDMA_TX, ADL_ABR, 4 words each. Every value is compared with LOG49 791-794.
6. Hello (MCU_REQ, poll MCU_RESP for up to ~100 ms), then bye.
7. Power down: MCU_REQ 0, GPS_PWR_EN 0, LDO37 off, with read-back.
8. `RESULT PASS`, `RESULT PASS-DIFF <n>` or `RESULT FAIL stage=<..> err=<..>`.

Verdict rules:
- FAIL: any SPI error; an address echo mismatch on any word except HSI_CTRL word 0 (the 4.9
  first-frame artefact, which echoes `00000000`); all 16 values 0 or 0xffffffff (dead bus); a
  hello timeout; or the power down failing.
- PASS: no FAIL, and the ROM-state words match 4.9 (HSI_CTRL words 1-3 = `00000000 00000007
  000034e8`, ADL_ABR = `00600000 00000001 00000000 00080000`).
- PASS-DIFF n: no FAIL, but n of those 7 ROM words differ. The bus, power and handshake work, and
  the differing words are worth a look before S2. The RNGDMA words (DMA ring pointers) are
  reported (`ref match k/4`) but never decide the verdict.

Expected kernel log, in order (the `ACPM-MFD` and `s2mps18-acpm` lines at boot):

```
ACPM-MFD: write policy sealed: rtc_reg_mask=... g3d_rail=1 touch_rails=1 shub_rail=1 (TOP/PMIC/other writes always refused)
s2mps18-acpm ...: S2MPS18 chip id ... touch rail requests allowed, shub LDO37 requests allowed; TOP/PMIC writes refused, no regulators registered
exynos-usi 13ac00c0.usi: USIv2 configured: sw_conf=00000002 con=00000000 option=0000000?
crownlte-gps-bcm47531 gps: GPS_PWR_EN driven 0 (standby); /sys/class/sec/gps/GPS_PWR_EN/value read-only (kernel claim only)
crownlte-shub-s1 spi20.0: BCM47752 hub S1: mode 3, 25000000 Hz, 8 bpw, MCU_REQ driven 0; LDO37 power via ACPM exact-rail policy; self-test at ~112 s uptime (ttyBCM, bbd and lhd paths not built)
... 112 s:
shub selftest: start uptime=112xxx ms (S1: no lhd, no patch, no ttyBCM)
shub selftest: pre sw_conf=0x2 usi_con=0x0 usi_opt=0x? l37ctrl=0x2c pwr_en=0 mcu_req=0 mcu_resp=0 host_req=0 src_rate=<Hz> policy=1
ACPM-MFD: shub rail update reg=0x6e val=0xc0 mask=0xc0 0x6e 0x2c -> 0xec from shub_l37_set+...: 0
shub selftest: ldo37 on l37ctrl 0x2c -> 0xec
shub selftest: nstdby high (GPS_PWR_EN readback 1), mcu_resp=? host_req=?
shub selftest: REG HSI_CTRL  @40104090: [00000000] 00000000 [40104094] 00000000 [40104098] 00000007 [4010409c] 000034e8 (ref match 4/4)
shub selftest: REG RNGDMA_RX @40104040: [40104040] 00914548 [40104044] 00002fff [40104048] 00000001 [4010404c] 00000000 (ref match 4/4)
shub selftest: REG RNGDMA_TX @40104060: [40104060] 00917548 [40104064] 000017ff [40104068] 00000000 [4010406c] 00000000 (ref match 4/4)
shub selftest: REG ADL_ABR   @401040a0: [401040a0] 00600000 [401040a4] 00000001 [401040a8] 00000000 [401040ac] 00080000 (ref match 4/4)
shub selftest: ssi frames=32 refused=0 echo_bad=0 rom_diff=0 zero_or_ff=7/16 src_rate=100000000 (spi max 25000000 Hz)
shub selftest: hello ok after N ms (P polls)
ACPM-MFD: shub rail update reg=0x6e val=0x00 mask=0xc0 0x6e 0xec -> 0x2c from shub_l37_set+...: 0
shub selftest: power down l37ctrl 0xec -> 0x2c pwr_en=0 mcu_req=0 (nstdby was raised)
shub selftest: RESULT PASS
```

Notes: `zero_or_ff` counts words that read exactly 0 or 0xffffffff. The 4.9 reference itself has 7
zero words, so 7/16 is normal; only 16/16 fails. `src_rate` before the first transfer is the
boot firmware's CHUB_USI00 rate. After it, spi-s3c64xx has asked for 25 MHz x 4 = 100 MHz
(4.9 did the same); if the CAL divider cannot give that, the controller reports a lower
`cur_speed` and the transfers still work at that rate. `mcu_resp`/`host_req` before power are
pins of an unpowered chip and are only logged.

Absent lines that must stay absent: `/dev/ttyBCM`, any `bbd`, `[SSPBBD]`, `PatchTimer`,
`SSI frame refused`, `POWER DOWN FAILED`, `shub rail ... refused`, a second `shub rail update ...
val=0xc0`.

adb checks after boot (read only):

```
adb shell dmesg | grep -E "shub selftest|shub rail|ACPM-MFD: write policy|13ac00c0.usi|crownlte-gps|crownlte-shub"
adb shell ls -l /dev/ttyBCM /dev/bbd_patch          # both: No such file or directory
adb shell cat /sys/class/sec/gps/GPS_PWR_EN/value   # 0
adb shell ls /sys/devices/platform/13ac0000.spi/spi_master/spi20/   # spi20.0
```

Expected userspace noise: the vendor `lhd` (class main, not critical) cannot open
`/dev/ttyBCM` and exits; init restarts it. This also happened on every earlier 6.12 ROM-RAM run.
`lhd` cannot write GPS_PWR_EN: the attribute has no store callback, so `open(O_WRONLY)` fails even
after the vendor rc `chmod 0664`. `mcu_power` does not exist in S1.

## 5. Failure signatures

| Log | Meaning | State left |
|---|---|---|
| no `crownlte-shub-s1` probe line; `spi20` absent | SPI controller or USI did not probe (look for `13ac0000.spi` / `13ac00c0.usi` errors, `Failed to get alias id`, clock errors) | nothing powered |
| `USIv2 configuration readback failed` on 13ac00c0 | SW_CONF or USI_CON did not take | nothing powered; the self-test aborts at the pre-dump |
| `RESULT FAIL stage=claim GPS_PWR_EN err=-517` | the gps driver did not probe | nothing written |
| `RESULT FAIL stage=SW_CONF is not SPI` / `USI_CON still in reset` / `L37CTRL is not 0x2c` / `GPS_PWR_EN is not 0` / `ACPM policy refuses LDO37` | pre-dump guard | nothing written |
| `shub rail val 0xc0 refused: LDO37 vsel not 0x2c` / `mode not 0b00/0b11` / `on-request limit` | transport precheck | nothing written; the off request then also runs and is refused or harmless |
| `shub rail val 0xc0: read-back 0x6e=..., expected 0xec` then `RESULT FAIL stage=W1 LDO37 on` | firmware did not apply it, or applied it differently | power down runs (off + read-back) |
| `shub selftest: spi_sync error` / `RESULT FAIL stage=SSI register read` | SPI transfer failed (clock, pins, controller) | powered down |
| `echo_bad=N` with `RESULT FAIL stage=SSI address echo wrong` | chip not answering in debug mode (no power, nSTANDBY, wrong SPI mode or CS) | powered down |
| `RESULT FAIL stage=SSI reads all 0 or all 1` | MISO stuck | powered down |
| `hello timeout after ... MCU_RESP never high` | MCU_REQ/MCU_RESP path, or the ROM does not answer the hello | powered down |
| `RESULT PASS-DIFF n` | works, but n ROM words differ from 4.9 | powered down |
| `POWER DOWN FAILED: LDO37 L37CTRL=... LDO37 MAY BE LEFT ON` | off request refused or not applied | LDO37 may stay on (1.8 V into the hub, as on 4.9 while lhd runs) until the next PMIC reset (reboot) |
| `SSI frame refused` + WARN | a code path built a frame outside the allowlist: a bug in this code | frame not sent |
| SError / panic around 112 s | CHUB register access faulted | see section 7 |

## 6. Hard guards (design section 6) in S1

| Guard | S1 status |
|---|---|
| G1 import allowlist, forbidden symbols | `scripts/crownlte-shub-guard.sh s1 drivers/sensorhub` runs on every build before the hub objects (order-only prerequisite in `drivers/sensorhub/brcm/Makefile`). A hit fails the build. It forbids `update_mcu_bin forced_to_download ssp_dl bootloader request_firmware request_firmware_direct firmware_request_nowarn mcu_update bbd_urgent_patch bcm_filsafe_reset_CPU bcm_reg32Iwrite RegWrite` (whole words). In S1 mode it also forbids any char device registration (`misc_register`, `register_chrdev*`, `alloc_chrdev_region`, `cdev_add`, `cdev_device_add`) and any `bbd_patch_file*` in the tree. Tested: a planted `request_firmware` call and a planted patch file both fail the guard; the real tree passes |
| G2 pinned patch / G3 read-only `/dev/bbd_patch` | n/a: there is no patch and no `/dev/bbd_*` (G1 enforces this) |
| G4 kernel debug-mode writes | none at all: S1 does not even have the 4.9 HSI_ERROR_STATUS W1C. `bcm_gps_mem.c` is not imported, and neither is `bcm477x_rpc_get_version` (S1b not built) |
| G5 stream framing / WARN on debug mode | no stream frame exists. `shub_ssi_frame()` is the only caller of `spi_sync*`. It accepts only the two `bcm_reg32Iread` shapes with the 16 allowlisted addresses, else WARN_ON_ONCE and -EPERM |
| G6 lhd configuration pinned | S2 (rom-ram). In S1 lhd cannot reach the hub: no ttyBCM, no mcu_power, read-only GPS_PWR_EN |
| G7 no kernel file I/O | no file I/O in the S1 code |
| G8 PMIC | `shub_rail`: only L37CTRL, only bits 7:6, only 0b11/0b00, vsel must read 0x2c, sealed once from DT, every other PMIC register refused (unchanged from int7) |

## 7. How the trial recovers

S1 is a standard ROM-RAM trial (RECOVERY only; BOOT stays 4.9). Nothing in S1 writes storage,
/efs, the PMIC (outside L37CTRL bits 7:6), or the hub's firmware. Its only effects are RAM state,
GPIO levels and one LDO enable bit.

- Normal: the self-test powers the hub down by itself. The trial continues as int7 (Android
  boots, then the DONE restart). The DONE restart resets the SoC; 4.9 then boots with LDO37
  as 4.9 expects (lhd powers it itself at 20 s, with `mcu_power` 0 then 1).
- Power down failed (LDO37 left on): 1.8 V on the hub I/O rail. That is the 4.9 operating state
  while lhd runs, so not harmful. The next reboot (DONE or a normal 4.9 boot) clears it, and 4.9's
  lhd also switches the rail off and on at start.
- Kernel hang (for example a bus stall on a CHUB access): the CL0 watchdog (30 s, pinged by the
  kernel) resets the phone. After a panic, `panic=30` reboots. The PMIC LDO state does not survive
  the reset into 4.9's own sequence.
- Stuck with no reset: hold Power + Volume Down for about 10 s. If the phone loops into RECOVERY,
  use Odin with bright-recovery.tar (RUN-SHEET).
- The C2 record cannot become UNCLEAN (no session is armed), so a failed S1 trial does not
  quarantine C2 for later packs. The int7 trial token (0xc2c20005) is not in this DTB, so this
  pack never spends a token.
- After return: save the serial log, read `/sys/fs/pstore/pmsg-ramoops-0`, restore bright
  RECOVERY (8763860c) and wait for `boot=booted` before the next reboot.

## 8. Config

`arch/arm64/configs/crownlte-shub-s1.config` is the full `.config`: `crownlte-int7.config` +
`crownlte_shub_s1.fragment`, then `olddefconfig`. Against int7 (`scripts/diffconfig`):
`SPI n -> y`, `+SPI_MASTER y`, `+SPI_S3C64XX y`, `+CROWNLTE_SEC_CLASS y`,
`+CROWNLTE_GPS_BCM47531 y`, `+SENSORS_SSP_BBD_S1 y`, `+NET_VENDOR_ADI y` (a menu with no driver
enabled) and about 200 new SPI-dependent symbols, all `n` (no SPI device driver other than the hub
self-test, no spidev, no SPI_MEM).

## 9. Artifacts (gekko)

| File | sha256 |
|---|---|
| `/mnt/ssd/shub/out/arch/arm64/boot/Image` (code 98be039b7) | c61012cf9169909b7d40b343a5888e56e640dfd2626b56febe8bf8102b910b1f |
| `/mnt/ssd/shub/dtb/exynos9810-crownlte-romram-v23a-int7-shub-s1.dtb` | 8dd5a0de3b0728137c8aed54d2fdbbadcaf5ba33a449ad6a867bdac7eadbee46 |
| `arch/arm64/configs/crownlte-shub-s1.config` (= `/mnt/ssd/shub/out/.config`) | 9ea6fd1c0781696289195f3571a5f299a3c2213145548e34da6eed6dd9f8b2f8 |
| loader (uniLoader, shim bbea959) | bd68fbfaad039de8343b4fcf5e2e06967eacb2b79862f41fa46ab0ab17237ea1 |
| `rom-ram/pack-romram-shub-s1/recovery.img` | ff8d29d5e97df74c024775831f7f8dee5453edbcd2f528e24cc50eb046e483ab |

Pack: `rom-ram/src/pack-rom-ram.py rom-ram/pack-romram-shub-s1 8dd5a0de...` with
`KO=/mnt/ssd/shub/out`, `DTB_NAME=exynos9810-crownlte-romram-v23a-int7-shub-s1.dtb`,
`SHIM=bbea9590b`, `RAMDISK=rom-ram/build-32/diagnostic-initramfs.cpio.gz` (82771399), parent
a8198be0, restore RECOVERY 8763860c: the same packer, shim, parent and ramdisk as int7. The image
holds the device MAC addresses (in the ramdisk), so keep it mode 0600 and do not publish it. Banner
`Linux version 6.12.93-crownlte-diag+`.

Build: `make O=/mnt/ssd/shub/out ARCH=arm64 LLVM=-18 Image`. The full build has 73 warnings, all
in `bcmdhd_101_16`, the same as int7; the new code adds none. W=1 gives 0 warnings for every
new or changed object: `crownlte-sec-class.o`, `acpm_mfd.o`, `s2mps18-acpm.o`, `spi-s3c64xx.o`,
`sec_gps_bcm47531.o`, `crownlte_shub_ssi.o`, `crownlte_shub_selftest.o`. The DTB adds no dtc
warning over int7.

## 10. Risks

- R1: first CHUB SPI access on 6.12. The CHUB pinctrl (13a80000) already probes on int7, so the
  block is up and clocked for the pinctrl. The SPI/USI registers are new. A fault there is a
  boot-time SError at the exynos-usi or spi-s3c64xx probe (before 112 s), which panics ->
  `panic=30` -> reboot into 4.9.
- R2: the legacy CAL VCLK for CHUB_USI00 may not support the 100 MHz set_rate. spi-s3c64xx then
  fails the transfer (-EINVAL from `clk_set_rate`), and the result is `RESULT FAIL stage=SSI
  register read` with the hub powered down. The fix would be an S1 respin with a lower
  `spi-max-frequency`.
- R3: the LDO37 on-value 0xec comes from the 4.9 source chain (section 3). The design's 0x6c
  (mode 0b01, "on in standby / PWREN") was wrong. If 0b11 turned out to be wrong too, the
  read-back would still show exactly what the PMIC took, and the off request restores 0x2c.
- R4: HOST_REQ keeps its EINT function, and the level is read through gpiod. 4.9 read the level
  the same way (`gpio_get_value(host_req)` in rxtx work). No IRQ is requested in S1.
- R5: the self-test runs while Android runs (112 s). It shares only the ACPM channel (serialized
  by the ACPM driver) and system_long_wq. The power-on window is about 200 ms.
- R6: MCU_RESP and HOST_REQ of an unpowered chip may float (4.9 pin config: MCU_RESP no pull).
  They are only logged before W1.
