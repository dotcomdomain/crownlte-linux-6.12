#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# MM0a host tests (Documentation/crownlte/mm0a-survey.md section 6).
# 1. The brief's forbidden-call grep on the driver: must print nothing.
# 2. The driver's only regmap_* identifiers are regmap_read and
#    device_node_to_regmap; its only syscon call is device_node_to_regmap.
# 3. The real drivers/soc/samsung/exynos9810-pd-survey.c, unchanged, compiled
#    against empty <linux/*.h> shims and mm0a-survey-test.c (read APIs only,
#    -Werror=implicit-function-declaration), run per scenario with the
#    harness checks (allowlisted offsets only, read counts, node refs, line
#    length, sample count).
# 4. Each scenario's lines wrapped into a synthetic READY-only capture and
#    judged by mm0a-eval.py: the expected PASS / INCONCLUSIVE / FAIL.
# 5. mm0a-eval-test.py: the synthetic evaluator cases, Sol R1's reproduction
#    fixtures (mm0a-fixtures/) and the real int16-sleepu-r7 capture if present.
# 6. The over-range change record under a 64 MiB address-space limit.
# 7. mm0a-dt-check.py on the committed trial/reference DTBs (PARTIAL without
#    pack inputs), Sol's mutated DTBs (FAIL) and the pack binding against a
#    tree without the UFS query guard (FAIL).
# Usage: tools/testing/crownlte/mm0a-survey-test.sh   (from the kernel tree)
set -eu
drv=drivers/soc/samsung/exynos9810-pd-survey.c
tt=tools/testing/crownlte
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
fail() { echo "mm0a-survey-test: FAIL: $*" >&2; exit 1; }

echo "== forbidden-call grep (brief section 2)"
if grep -nE 'regmap_(write|update|set|clear|raw|bulk_write|multi_reg)|regmap_init|devm_regmap|syscon_regmap_lookup|syscon_node_to_regmap|of_syscon_register|of_clk_get|\bclk_|\bdevm_clk|reset_control|hwspin|writel|iowrite|ioremap|of_iomap|\bcal_|exynos_smc|arm_smccc|pm_runtime|genpd|dev_pm_domain|iommu|device_lock' "$drv"; then
	fail "forbidden-call grep matched"
fi
echo "(no output)"

echo "== regmap/syscon calls"
ids=$(grep -oE '\b[a-z_0-9]*(regmap|syscon)[a-z_0-9]*\(' "$drv" | sort -u | tr '\n' ' ')
echo "$ids"
[ "$ids" = "device_node_to_regmap( regmap_read( " ] || fail "unexpected regmap/syscon calls: $ids"

echo "== harness"
mkdir -p "$t/inc/linux/mfd"
for h in $(sed -n 's/^#include <\(linux\/[^>]*\)>.*/\1/p' "$drv"); do
	: > "$t/inc/$h"
done
gcc -std=gnu11 -Wall -Wno-unused-function -Werror=implicit-function-declaration \
	-Werror=incompatible-pointer-types -Werror=int-conversion \
	-I"$t/inc" -Idrivers/soc/samsung -o "$t/h" "$tt/mm0a-survey-test.c"

# scenario expected-result [texts the report must contain]
run() {
	sc=$1; exp=$2; shift 2
	"$t/h" "$sc" > "$t/$sc.txt" 2> "$t/$sc.err" || { cat "$t/$sc.err"; fail "harness $sc"; }
	cat "$t/$sc.err"
	n=$#
	while [ "$n" -gt 0 ]; do
		set -- "$@" --want "$1"
		shift
		n=$((n - 1))
	done
	python3 "$tt/mm0a-eval-test.py" --kernel "$t/$sc.txt" --expect "$exp" "$@" || fail "eval $sc"
}
run normal PASS "periodic observed: 8 of 8" "candidate G2D verdicts=on:0,off:10,ind:0 stable=yes"
run retry PASS "first_phase: late_init" "periodic observed: 8 of 8"
run final FAIL "final"
run rej-phandle FAIL "reason=phandle"
run rej-compat FAIL "reason=compat"
run rej-res FAIL "reason=res"
run rej-clocks FAIL "reason=clocks"
run rej-resets FAIL "reason=resets"
run rej-hwlocks FAIL "reason=hwlocks"
run badcount FAIL "survey-config rejected"
run readerr FAIL "IVA:00000000/ERR22" "done errors=1"
run toggle PASS "changes between observed samples: 144"
run partial PASS "candidate MFC verdicts=on:0,off:0,ind:10"
run cfgmismatch PASS "candidate G2D verdicts=on:10,off:0,ind:0 stable=yes cfgmismatch_samples=10"
run nodecon PASS
run unbound PASS
run reboot INCONCLUSIVE "summary record missing"
run early-reboot INCONCLUSIVE "only 0 of 8 periodic samples"
run nonode INCONCLUSIVE "none of the target records"
run disabled INCONCLUSIVE "none of the target records"
n=$(grep -c '^mmpd-survey: changes part=' "$t/toggle.txt")
[ "$n" -eq 18 ] || fail "toggle: $n change lines, expected 18"
awk '{ if (length($0) > m) m = length($0) } END { print "longest line:", m, "bytes" }' "$t"/*.txt

echo "== evaluator cases (synthetic, Sol R1 fixtures, real r7 capture if present)"
python3 "$tt/mm0a-eval-test.py"

echo "== bounded parsing under a 64 MiB address-space limit (Sol R1 S5)"
fx=$tt/mm0a-fixtures
xz -dc "$fx/changes-memory.bin.xz" > "$t/changes-memory.bin"
rc=0
( ulimit -v 65536; python3 "$tt/mm0a-eval.py" "$t/changes-memory.bin" --runner success \
	--runner-version t --static pass > "$t/mem.log" 2>&1 ) || rc=$?
tail -1 "$t/mem.log"
[ "$rc" -eq 1 ] && ! grep -q MemoryError "$t/mem.log" || fail "changes-memory: rc $rc"

echo "== DT check regressions (Sol R1 S4)"
dtc=${MM0A_DTC:-/mnt/ssd/mm0a-out/scripts/dtc/dtc}
i14=${MM0A_I14CHECK:-/mnt/ssd/int14-tools/i14check.py}
if [ -x "$dtc" ] && [ -f "$i14" ]; then
	P=exynos9810-crownlte-romram-v23a-int16-mm0a
	for f in $P $P-ref dt-empty-node dt-mutation; do
		xz -dc "$fx/$f.dtb.xz" > "$t/$f.dtb"
	done
	dtck() { python3 "$tt/mm0a-dt-check.py" --i14check "$i14" --dtc "$dtc" --ref "$t/$P-ref.dtb" "$@"; }
	rc=0; dtck --trial "$t/$P.dtb" --dts-dir arch/arm64/boot/dts/exynos > "$t/dt1.log" || rc=$?
	tail -1 "$t/dt1.log"
	[ "$rc" -eq 3 ] || fail "trial DTB without pack inputs: rc $rc, expected 3 (PARTIAL)"
	for f in dt-empty-node dt-mutation; do
		rc=0; dtck --trial "$t/$f.dtb" > "$t/$f.log" || rc=$?
		grep -E '^FAIL' "$t/$f.log" | head -3
		[ "$rc" -eq 1 ] || fail "$f: rc $rc, expected 1 (FAIL)"
	done
	# the pack binding refuses a tree without the UFS query guard (52cf5131c)
	if git cat-file -e 52cf5131c^{commit} 2>/dev/null && [ -d /mnt/ssd/mm0a-out ]; then
		rc=0; dtck --trial "$t/$P.dtb" --extracted "$t/$P.dtb" --config /mnt/ssd/mm0a-out/.config \
			--tree . --build-dir /mnt/ssd/mm0a-out --image /mnt/ssd/mm0a-out/arch/arm64/boot/Image \
			--guard-commit 52cf5131c --survey-commit HEAD > "$t/dt2.log" || rc=$?
		grep -E 'guard' "$t/dt2.log"
		[ "$rc" -eq 1 ] && grep -q 'FAIL  binding: guard commit' "$t/dt2.log" || fail "binding without guard: rc $rc"
	fi
else
	echo "skip: no $dtc or $i14"
fi
echo "mm0a-survey-test: PASS"
