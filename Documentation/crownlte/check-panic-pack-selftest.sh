#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# Self-test of check-panic-pack.sh on real builds plus generated fixtures.
#
#   check-panic-pack-selftest.sh <kernel tree> <build dir with vmlinux.a>
#       <daily .config> <daily Image> <trial .config> <trial Image>
#       <trial DTB without marker> <dtc>
#
# Fixtures (in a private temporary directory, removed on exit): the DTB with
# the trial marker node and a /chosen nonce, the DTB with every
# samsung,trial-* property removed (a daily-shaped DTB), and small packs
# (recovery.img + manifest.json) that are right or wrong on purpose.
# Every case states the expected result and, for a FAIL, the assertion that
# must fail. The cpuidle-exynos9810 restart notifier (INT_MAX, see the
# report) is waived in every case but one, which shows that S1 flags it.
set -eu
[ $# -eq 8 ] || { sed -n '4,8p' "$0"; exit 2; }
tree=$1 build=$2 dcfg=$3 dimg=$4 tcfg=$5 timg=$6 dtb=$7 dtc=$8
here=$(cd "$(dirname "$0")" && pwd)
chk=$here/check-panic-pack.sh
w=$(mktemp -d "${TMPDIR:-/tmp}/panic-pack-selftest.XXXXXX")
trap 'rm -rf -- "$w"' EXIT
WAIVE="--waive drivers/cpuidle/cpuidle-exynos9810.c:e9810_restart_nb"
NONCE=0123456789abcdef

# -- DTB fixtures
"$dtc" -q -I dtb -O dts -o "$w/base.dts" "$dtb"
python3 -I - "$w/base.dts" "$w/marker.dts" "$w/daily.dts" "$NONCE" <<'PY'
import re, sys
src, marker, daily, nonce = sys.argv[1:]
t = open(src).read()
# the marker node at the root (#address-cells 2, #size-cells 1) and the nonce
m = t.rstrip()
assert m.endswith("};")
node = ('\n\ttrial-panic-reset@14060000 {\n\t\tcompatible = "samsung,trial-panic-reset";\n'
        '\t\treg = <0x00 0x14060000 0x4000>;\n\t};\n')
mt = m[:-2] + node + "};\n"
mt, n = re.subn(r"(\n\tchosen \{\n)", r'\1\t\tcrownlte,panic-test-nonce = "%s";\n' % nonce, mt, count=1)
assert n == 1
open(marker, "w").write(mt)
# daily-shaped: no samsung,trial-* / crownlte,trial-* property
dt, n = re.subn(r"\n\t*(samsung|crownlte),trial-[\w-]+( = [^;]*)?;", "", t)
assert n > 0
open(daily, "w").write(dt)
PY
"$dtc" -q -I dts -O dtb -o "$w/marker.dtb" "$w/marker.dts"
"$dtc" -q -I dts -O dtb -o "$w/daily.dtb" "$w/daily.dts"

# -- pack fixtures: mkpack <dir> <dtb> <panic_reset> <panic_test> [extra files]
mkpack() {
	d=$w/$1 && shift
	mkdir -p "$d"
	head -c 65536 /dev/urandom > "$d/recovery.img"
	python3 -I - "$d" "$timg" "$@" <<'PY'
import hashlib, json, sys
d, img, dtb, pr, pt = sys.argv[1:6]
h = lambda p: hashlib.sha256(open(p, "rb").read()).hexdigest()
json.dump({"recovery_sha256": h(d + "/recovery.img"),
           "daily_boot_sha256": "b" * 64,
           "panic_reset": pr, "panic_test": pt,
           "psci_compatible": ["arm,psci"],
           "Image_sha256": h(img), "dtb_sha256": h(dtb)},
          open(d + "/manifest.json", "w"), indent=1)
PY
}
mkpack pack-off "$dtb" off off
mkpack pack-on "$w/marker.dtb" on "$NONCE"
mkpack pack-lie "$w/marker.dtb" off off
mkpack pack-bad "$w/marker.dtb" on "$NONCE"
: > "$w/pack-bad/boot.img"
: > "$w/pack-bad/daily-boot.tar"
sha() { sha256sum "$1/recovery.img" | cut -c1-64; }

pass=0 fail=0
# case <name> <expect PASS|FAIL> <must-fail text or -> args...
case_() {
	name=$1 want=$2 needle=$3 && shift 3
	if "$chk" --src "$tree" --objects "$build/vmlinux.a" "$@" > "$w/out" 2>&1; then
		got=PASS
	else
		rc=$?
		[ $rc -eq 1 ] && got=FAIL || got="ERROR($rc)"
	fi
	ok=1
	[ "$got" = "$want" ] || ok=0
	if [ "$want" = FAIL ] && [ "$needle" != - ] &&
	   ! grep -E '^FAIL' "$w/out" | grep -qF -- "$needle"; then
		ok=0
	fi
	if [ $ok -eq 1 ]; then
		pass=$((pass + 1))
		printf 'ok   %-58s %s %s\n' "$name" "$got" "$(tail -n1 "$w/out" | sed 's/^RESULT [A-Z]*: //')"
	else
		fail=$((fail + 1))
		printf 'BAD  %-58s got %s, want %s (%s)\n' "$name" "$got" "$want" "$needle"
		grep -E '^(FAIL|ERROR)' "$w/out" | sed 's/^/     /'
	fi
	grep -E '^(FAIL|WAIVED)' "$w/out" | sed 's/^/       | /' | head -n 6
}

case_ "daily build, daily-shaped DTB" PASS - $WAIVE \
	--mode daily --config "$dcfg" --image "$dimg" --dtb "$w/daily.dtb"
case_ "daily build, no waiver: S1 flags the cpuidle notifier" FAIL \
	"cpuidle-exynos9810.c" --mode daily --config "$dcfg" --image "$dimg" --dtb "$w/daily.dtb"
case_ "daily build, r13 trial DTB (trial-* properties)" FAIL \
	"no samsung,trial-* or crownlte,trial-* property" $WAIVE \
	--mode daily --config "$dcfg" --image "$dimg" --dtb "$dtb"
case_ "daily build, marker+nonce DTB" FAIL "DTB: no samsung,trial-panic-reset" $WAIVE \
	--mode daily --config "$dcfg" --image "$dimg" --dtb "$w/marker.dtb"
case_ "daily config, trial Image (strings)" FAIL "Image: no 'trial panic reset:' string" $WAIVE \
	--mode daily --config "$dcfg" --image "$timg" --dtb "$w/daily.dtb"
case_ "trial config as daily (options set)" FAIL "# CONFIG_CROWNLTE_TRIAL_PANIC_RESET is not set" $WAIVE \
	--mode daily --config "$tcfg" --image "$dimg" --dtb "$w/daily.dtb"
case_ "trial build, r13 DTB (no marker), pack off/off" PASS - $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$dtb" \
	--pack "$w/pack-off" --expect-recovery-sha256 "$(sha "$w/pack-off")"
case_ "trial build, marker+nonce DTB, pack on/nonce" PASS - $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" \
	--pack "$w/pack-on" --expect-recovery-sha256 "$(sha "$w/pack-on")"
case_ "trial build, r13 DTB, no --pack" FAIL "manifest checks: no --pack given" $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$dtb"
case_ "trial build, marker DTB, manifest says off" FAIL "manifest panic_reset" $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" \
	--pack "$w/pack-lie" --expect-recovery-sha256 "$(sha "$w/pack-lie")"
case_ "trial build, marker DTB, wrong expected recovery hash" FAIL \
	"expected hash for run-trial.sh" $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" \
	--pack "$w/pack-on" --expect-recovery-sha256 "$(printf '%064d' 0)"
case_ "trial build, pack with boot.img and a .tar" FAIL "no .tar, .tar.md5 or boot.img" $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" \
	--pack "$w/pack-bad" --expect-recovery-sha256 "$(sha "$w/pack-bad")"
case_ "daily config + daily Image as trial with marker DTB" FAIL \
	"=> CONFIG_CROWNLTE_TRIAL_PANIC_RESET=y" $WAIVE \
	--mode trial --config "$dcfg" --image "$dimg" --dtb "$w/marker.dtb" \
	--pack "$w/pack-on" --expect-recovery-sha256 "$(sha "$w/pack-on")"
case_ "trial build, r13 DTB with the marker pack's manifest" FAIL "dtb_sha256" $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$dtb" \
	--pack "$w/pack-on" --expect-recovery-sha256 "$(sha "$w/pack-on")"
echo "selftest: $pass ok, $fail bad"
[ "$fail" -eq 0 ]
