# Linux 6.12 for the Galaxy Note9 (SM-N960F, Exynos 9810)

Android Common Kernel `android16-6.12` (6.12.93) with a crownlte port. Experimental.

## Build

```sh
sudo apt install clang-18 lld-18 llvm-18 make bc bison flex libssl-dev libelf-dev
mkdir ../out && cp arch/arm64/configs/crownlte-int14.config ../out/.config
make O=../out ARCH=arm64 LLVM=-18 olddefconfig
make O=../out ARCH=arm64 LLVM=-18 -j$(nproc) Image dtbs

# DTB: built with build-dtb.sh from crownlte-rom-ram, not by kbuild
KSRC=$PWD KO=$PWD/../out ../crownlte-rom-ram/build-dtb.sh \
  arch/arm64/boot/dts/exynos/exynos9810-crownlte-romram-v23a-int14.dts int14.dtb
```

Output: `../out/arch/arm64/boot/Image` and `int14.dtb`. Keep the output directory outside
the source tree; the Mali driver does not build with `O=out` inside it. `main` builds with
`crownlte-int14.config`; the trial DTBs of each stage are listed in
`Documentation/crownlte/integration-16.md`.

## Branches

- `main`: integration 16, the newest integration that ran on the phone (int14 base, the
  int15 hardware gates, charger and power-off work, sleep trial switches).
  Current status: [STATUS.md](https://github.com/dotcomdomain/crownlte-port-notes/blob/main/STATUS.md).
- `crownlte-integration-17`: int16 + config parity, UFS query guard, MM0a survey. Built, not run.
- `crownlte-sleep`: suspend to RAM on top of int16 (`Documentation/crownlte/sleep-1.md`).
- `crownlte-modem-1`, `crownlte-tee-r1`, `crownlte-panic-restart`, `crownlte-trng`,
  `crownlte-camstub`, `crownlte-mm0a-pack`: feature branches. Notes are in
  `Documentation/crownlte/`.
- `crownlte-bt`, `crownlte-suspend-s0`, `crownlte-c2-*`, `crownlte-audio-*`: the 2026-11-08
  feature branches; all but `crownlte-suspend-s1` are merged into `main`.

## Boot

Boot it from RECOVERY with [crownlte-boot-shim](https://github.com/dotcomdomain/crownlte-boot-shim) and
[crownlte-rom-ram](https://github.com/dotcomdomain/crownlte-rom-ram). Do not flash it to BOOT.

License: GPL-2.0, except `firmware/exynos9810_acpm_tmu.fw` (Samsung).
