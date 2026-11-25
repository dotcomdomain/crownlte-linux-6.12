#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# Host-side model check of the crownlte trial panic route.
# Usage: run.sh [kernel source tree] (default: the tree containing this file)
#
# 1. cuts the "trial-route-model" region out of
#    drivers/soc/samsung/exynos9810-diagnostic-restart.c unchanged;
# 2. builds model.c against it and runs every interleaving of each scenario
#    plus the sequential store checks: must PASS;
# 3. builds every mutant from mutants.py: each must FAIL (be killed).
# Exit 0 only if the real code passes and every mutant is killed.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
tree=${1:-$(cd "$here/../../.." && pwd)}
src=$tree/drivers/soc/samsung/exynos9810-diagnostic-restart.c
CC=${CC:-cc}
work=$(mktemp -d "${TMPDIR:-/tmp}/panic-route-model.XXXXXX")
trap 'rm -rf -- "$work"' EXIT

# the region: after the comment block naming "trial-route-model: begin",
# up to the "trial-route-model: end" line
awk '
	/trial-route-model: begin/ { state = 1; next }
	state == 1 && /^ \*\/$/ { state = 2; next }
	/trial-route-model: end/ { state = 3 }
	state == 2 { print }
' "$src" > "$work/region.inc"
test -s "$work/region.inc" || { echo "region not found in $src"; exit 2; }
echo "region: $(wc -l < "$work/region.inc") lines from $src"

build() {	# build <region file> <binary>
	mkdir -p "$work/b"
	cp "$here/model.c" "$work/b/model.c"
	cp "$1" "$work/b/region.inc"
	$CC -std=gnu11 -O1 -U_FORTIFY_SOURCE -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -Wno-clobbered \
		-o "$2" "$work/b/model.c"
}

build "$work/region.inc" "$work/model"
echo "== real code"
"$work/model" || { echo "REAL CODE FAILED"; exit 1; }

echo "== mutants"
python3 "$here/mutants.py" "$work/region.inc" "$work/m" > "$work/mutants.txt"
total=0
killed=0
while IFS="$(printf '\t')" read -r name desc; do
	total=$((total + 1))
	if ! build "$work/m/$name.inc" "$work/m/$name" 2> "$work/m/$name.cc"; then
		echo "mutant $name: does not compile"
		cat "$work/m/$name.cc"
		exit 2
	fi
	# interleavings alone, for the report (units may also kill it)
	if MODEL_SKIP_UNITS=1 "$work/m/$name" > "$work/m/$name.sc" 2>&1; then
		sc="scenarios: survived"
	else
		sc="scenarios: killed"
	fi
	if "$work/m/$name" > "$work/m/$name.out" 2>&1; then
		echo "SURVIVED $name ($desc) [$sc]"
	else
		killed=$((killed + 1))
		echo "killed   $name ($desc) [$sc]: $(grep -m1 -E '^(VIOLATION|UNIT FAIL|VACUOUS)' "$work/m/$name.out")"
	fi
done < "$work/mutants.txt"
echo "mutants: $killed of $total killed"
test "$killed" -eq "$total"
