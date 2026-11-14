#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Host test of the crownlte sleep-2 brightness port: compiles the 4.9
# dimming.c copy and panel_brt49.c (drivers/video/fbdev/exynos/dpu_9810/
# panel49/) with tools/testing/crownlte/panel-brt-test.c and checks them
# against what the 4.9 kernel printed for this panel
# (panel-brt-oracle.h: vote49.py + oracle49.py over the last_kmsg
# captures) and against the byte-verified 44700 sequence. Also checks that
# the DT samsung,mtp-expect of exynos9810-crownlte-sleep2.dtsi is the
# oracle's MTP. Documentation/crownlte/sleep-2.md section 5.
# Usage: tools/testing/crownlte/panel-brt-test.sh   (from the kernel tree)
set -eu
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
p=drivers/video/fbdev/exynos/dpu_9810/panel49
d=tools/testing/crownlte
cc -std=gnu11 -Wall -Werror -Wno-unused-function -Wno-format -O2 \
	-D'__maybe_unused=__attribute__((unused))' -DPANEL49_DIMMING \
	-I"$p" -I"$d" -o "$t/t" "$d/panel-brt-test.c" "$p/panel_brt49.c" \
	"$p/dimming.c" -lm
dt=$(sed -n '/samsung,mtp-expect/,/\];/p' \
	arch/arm64/boot/dts/exynos/exynos9810-crownlte-sleep2.dtsi |
	sed 's/.*\[//; s/\].*//' | tr -s ' \t\n' ' ' | sed 's/^ //; s/ $//')
or=$(sed -n 's/.*oracle_mtp\[34\] = { \(.*\) };/\1/p' "$d/panel-brt-oracle.h" |
	sed 's/0x//g; s/,//g')
if [ "$dt" != "$or" ]; then
	echo "FAIL: DT samsung,mtp-expect [$dt] != oracle [$or]"
	exit 1
fi
echo "DT samsung,mtp-expect matches the 4.9 oracle MTP"
"$t/t" | grep -v '^\[\|^V\|^[0-9]\|^init_dimming\|^elapsed\|^$'
