#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Host unit test of the CAL clock status readback (sleep-3 R1, Sol R1-S1).
# Compiles the real drivers/soc/samsung/cal-if/cal-clk-status.c, unchanged,
# against the real CAL headers (cmucal.h, ra.h, pwrcal.h,
# exynos9810/cmucal-node.h) with shims for readl()/writel() and the node
# lookup, and checks cal_clk_is_enabled() on the user mux the display aclk
# depends on. The field positions come from the real SFR tables (what
# ra_init() -> ra_get_sfr_address() puts into the node), and the chain from
# the sleep-3 DT to them is checked first:
#   decon_f aclk = clock 850 = GATE_DPU -> parent UMUX_CLKCMU_DPU_BUS
#   -> CAL MUX_CLKCMU_DPU_BUS_USER -> PLL_CON0 (CMU_DPU + 0x100) MUX_SEL / BUSY
# Documentation/crownlte/sleep-3.md section 9.
# Usage: tools/testing/crownlte/cal-clk-status-test.sh   (from the kernel tree)
set -eu
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
c=drivers/soc/samsung/cal-if
sfr=$c/exynos9810/cmucal-sfr.c
node=$c/exynos9810/cmucal-node.c
leg=drivers/clk/samsung/clk-exynos9810-legacy.c
dts=arch/arm64/boot/dts/exynos/exynos9810-crownlte-sleep3.dtsi

fail() { echo "cal-clk-status-test: $*" >&2; exit 1; }

# DT -> clock -> CAL id
grep -q 'clocks = <&{/clock-controller@15a80000} 850>;' "$dts" || fail "sleep3 aclk is not clock 850"
grep -q 'clock-names = "aclk";' "$dts" || fail "sleep3 aclk name"
gd=$(printf '#include <dt-bindings/clock/exynos9810.h>\nGATE_DPU\n' | cpp -P -Iinclude - | tail -n 1)
[ "$(( $gd ))" -eq 850 ] || fail "GATE_DPU is $gd, not 850"
grep -q 'HWACG_VCLK(GATE_DPU, DPU_QCH_DPU, "GATE_DPU_DPU", "UMUX_CLKCMU_DPU_BUS",' "$leg" ||
	fail "GATE_DPU parent is not UMUX_CLKCMU_DPU_BUS"
grep -q 'HWACG_VCLK(UMUX_CLKCMU_DPU_BUS, MUX_CLKCMU_DPU_BUS_USER, "UMUX_CLKCMU_DPU_BUS",' "$leg" ||
	fail "UMUX_CLKCMU_DPU_BUS is not CAL MUX_CLKCMU_DPU_BUS_USER"
# CAL node: offset = MUX_SEL, status = BUSY
grep -q 'CLK_MUX(MUX_CLKCMU_DPU_BUS_USER, cmucal_mux_clkcmu_dpu_bus_user_parents, PLL_CON0_MUX_CLKCMU_DPU_BUS_USER_MUX_SEL, PLL_CON0_MUX_CLKCMU_DPU_BUS_USER_BUSY,' "$node" ||
	fail "CLK_MUX(MUX_CLKCMU_DPU_BUS_USER) fields"
field() {
	sed -n "s/^[[:space:]]*SFR_ACCESS($1, *\([0-9][0-9]*\), *\([0-9][0-9]*\), *PLL_CON0_MUX_CLKCMU_DPU_BUS_USER),.*/\1 \2/p" "$sfr"
}
sel=$(field PLL_CON0_MUX_CLKCMU_DPU_BUS_USER_MUX_SEL)
busy=$(field PLL_CON0_MUX_CLKCMU_DPU_BUS_USER_BUSY)
off=$(sed -n 's/^[[:space:]]*SFR(PLL_CON0_MUX_CLKCMU_DPU_BUS_USER, *\(0x[0-9a-fA-F]*\), *DPU),.*/\1/p' "$sfr")
[ -n "$sel" ] && [ -n "$busy" ] && [ -n "$off" ] || fail "SFR fields of PLL_CON0_MUX_CLKCMU_DPU_BUS_USER"
grep -q 'SFR_BLOCK(DPU, 0x16000000, 0x8000),' "$sfr" || fail "CMU_DPU block"
# shellcheck disable=SC2086
set -- $sel $busy

mkdir -p "$t/linux"
cat > "$t/linux/types.h" <<'EOF'
#ifndef SHIM_TYPES_H
#define SHIM_TYPES_H
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#define __iomem
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef uint64_t phys_addr_t;
#endif
EOF
cat > "$t/linux/io.h" <<'EOF'
#ifndef SHIM_IO_H
#define SHIM_IO_H
#include <linux/types.h>
static inline u32 readl(const volatile void __iomem *a) { return *(const volatile u32 *)a; }
static inline void writel(u32 v, volatile void __iomem *a) { *(volatile u32 *)a = v; }
#endif
EOF
printf '#include <linux/types.h>\n' > "$t/linux/kernel.h"
# the CAL options of crownlte-int13.config (CMUCAL_DEBUG off: vclk.h stubs,
# whose unused parameters the kernel does not warn about either)
cc -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Werror -O2 -I"$t" -I"$c" \
	-DCONFIG_CMUCAL -DCONFIG_CMUCAL_QCH_IGNORE_SUPPORT \
	-DSEL_SHIFT="$1" -DSEL_WIDTH="$2" -DBUSY_SHIFT="$3" -DBUSY_WIDTH="$4" -DCON0_OFF="$off" \
	-o "$t/t" tools/testing/crownlte/cal-clk-status-test.c
"$t/t"
