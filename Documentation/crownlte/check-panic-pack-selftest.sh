#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# Self-test of check-panic-pack.sh on real builds plus generated fixtures.
#
#   check-panic-pack-selftest.sh <kernel tree>
#       <daily objdir> <daily .config> <daily Image>
#       <trial objdir> <trial .config> <trial Image>
#       <trial DTB without marker> <dtc>
#
# An objdir holds the vmlinux.a and vmlinux of that build (the build dir,
# or a copy made with cp -p). Fixtures (in a private temporary directory,
# removed on exit): DTBs with the marker property on the diagnostic-restart
# node and a /chosen nonce, with the marker on a node the kernel does not
# select, with a bad reg, in the old node form, a daily-shaped DTB; small
# packs (recovery.img + manifest.json) right or wrong on purpose; a PC
# ledger copy; a git tree with whitespace-form restart registrations; a
# foreign vmlinux; a daily Image with bare trial strings appended.
# Every case states the expected result and, for a FAIL, the assertions
# that must fail ("|" separates several). MUSTPASS names an assertion that
# must also PASS. The cpuidle-exynos9810 restart notifier (INT_MAX, waiver
# approved) is waived in every case but one, which shows that S1 flags it.
set -eu
[ $# -eq 9 ] || { sed -n '4,9p' "$0"; exit 2; }
tree=$1 dobj=$2 dcfg=$3 dimg=$4 tobj=$5 tcfg=$6 timg=$7 dtb=$8 dtc=$9
here=$(cd "$(dirname "$0")" && pwd)
chk=$here/check-panic-pack.sh
w=$(mktemp -d "${TMPDIR:-/tmp}/panic-pack-selftest.XXXXXX")
trap 'rm -rf -- "$w"' EXIT
WAIVE="--waive drivers/cpuidle/cpuidle-exynos9810.c:e9810_restart_nb"
D="--src $tree --objects $dobj/vmlinux.a"
T="--src $tree --objects $tobj/vmlinux.a"
NONCE=0123456789abcdef

# -- DTB fixtures
"$dtc" -q -I dtb -O dts -o "$w/base.dts" "$dtb"
python3 -I - "$w" "$NONCE" <<'PY'
import re, sys
w, nonce = sys.argv[1:]
t = open(w + "/base.dts").read()
NODE = "\n\tdiagnostic-restart@14060000 {\n"
assert t.count(NODE) == 1
COMPAT = '"samsung,exynos9810-crownlte-diagnostic-restart"'
def put(name, text):
    open("%s/%s.dts" % (w, name), "w").write(text)
def prop(text, p):			# add a property to the diagnostic node
    return text.replace(NODE, NODE + "\t\t%s;\n" % p)
def with_nonce(text):
    text, n = re.subn(r"(\n\tchosen \{\n)", r'\1\t\tcrownlte,panic-test-nonce = "%s";\n' % nonce, text, count=1)
    assert n == 1
    return text
def before(text, node):			# a node right before the diagnostic node
    return text.replace(NODE, "\n" + node + NODE)
def after_root(text, node):		# a node at the end of the root
    m = text.rstrip()
    assert m.endswith("};")
    return m[:-2] + node + "};\n"
mk = prop(t, "samsung,trial-panic-reset")
put("marker", with_nonce(mk))
put("marker-nononce", mk)
# a disabled first node: the kernel selects it, so no guard and no route
put("dupdis", before(mk, "\tdiagnostic-restart-shadow@14060000 {\n\t\tcompatible = %s;\n"
                     "\t\treg = <0x00 0x14060000 0x4000>;\n\t\tstatus = \"disabled\";\n\t};\n" % COMPAT))
# two enabled nodes, the marker on the second: the kernel selects the first
put("dup2", before(mk, "\tdiagnostic-restart-first@14060000 {\n\t\tcompatible = %s;\n"
                   "\t\treg = <0x00 0x14060000 0x4000>;\n\t};\n" % COMPAT))
# the selected node with the marker and a second reg entry
r2, n = re.subn(r"(diagnostic-restart@14060000 \{\n(?:\t\t[^\n]*\n)*?\t\treg = <0x00 0x14060000 0x4000)>;",
                r"\1 0x00 0x14070000 0x1000>;", mk, count=1)
assert n == 1
put("reg2", r2)
# a valued marker (not an empty boolean)
put("markerval", prop(t, "samsung,trial-panic-reset = <0x01>"))
# the superseded node form
put("nodeform", after_root(t, '\n\ttrial-panic-reset@14060000 {\n\t\tcompatible = '
                           '"samsung,trial-panic-reset";\n\t\treg = <0x00 0x14060000 0x4000>;\n\t};\n'))
# daily-shaped: no samsung,trial-* / crownlte,trial-* property
dt, n = re.subn(r"\n\t*(samsung|crownlte),trial-[\w-]+( = [^;]*)?;", "", t)
assert n > 0
put("daily", dt)
put("daily-marker", prop(dt, "samsung,trial-panic-reset"))
PY
for f in marker marker-nononce dupdis dup2 reg2 markerval nodeform daily daily-marker; do
	"$dtc" -q -I dts -O dtb -o "$w/$f.dtb" "$w/$f.dts"
done

# -- pack fixtures: mkpack <dir> <dtb> <panic_reset> <panic_test>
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
mkpack pack-dupdis "$w/dupdis.dtb" off off
mkpack pack-dup2 "$w/dup2.dtb" off off
mkpack pack-reg2 "$w/reg2.dtb" on off
mkpack pack-markerval "$w/markerval.dtb" on off
mkpack pack-nodeform "$w/nodeform.dtb" off off
mkpack pack-nononce "$w/marker-nononce.dtb" on off
# recovery.img as a symlink to another pack's image (manifest hash matches)
mkdir "$w/pack-link"
ln -s ../pack-on/recovery.img "$w/pack-link/recovery.img"
cp "$w/pack-on/manifest.json" "$w/pack-link/manifest.json"
# packer build output: allowed shape, and a bad one
mkpack pack-build "$w/marker-nononce.dtb" on off
: > "$w/pack-build/loader-build.log"
mkdir "$w/pack-build/shim-out" "$w/pack-build/shim-src"
: > "$w/pack-build/shim-src/shim.c"
ln -s ../shim-src/shim.c "$w/pack-build/shim-out/shim.c"
mkpack pack-build-bad "$w/marker-nononce.dtb" on off
mkdir "$w/pack-build-bad/loader-build.log" "$w/pack-build-bad/shim-out" "$w/pack-build-bad/shim-src"
ln -s /etc/hostname "$w/pack-build-bad/shim-out/host"
: > "$w/pack-build-bad/shim-src/recovery.tar"
sha() { sha256sum "$1/recovery.img" | cut -c1-64; }

# -- PC ledger copies (A8.4: one file per reserved nonce)
mkdir "$w/ledger" "$w/ledger-used"
: > "$w/ledger/fedcba9876543210"
: > "$w/ledger-used/fedcba9876543210"
: > "$w/ledger-used/$NONCE"
L="--ledger-dir $w/ledger"

# -- a git tree with whitespace-form registrations at priority >= 255
mkdir -p "$w/srcfix/drivers/fix"
cat > "$w/srcfix/drivers/fix/ws1.c" <<'EOF'
static struct notifier_block ws1_nb = {
	.notifier_call = ws1_restart,
	. priority = 255,
};
static int __init ws1_init(void)
{
	return register_restart_handler (&ws1_nb);
}
EOF
cat > "$w/srcfix/drivers/fix/ws2.c" <<'EOF'
static struct notifier_block ws2_nb;
static int __init ws2_init(void)
{
	ws2_nb . priority
		= 300;
	return register_restart_handler
		(&ws2_nb);
}
EOF
git -C "$w/srcfix" init -q
git -C "$w/srcfix" add .
git -C "$w/srcfix" -c user.name=selftest -c user.email=selftest@invalid commit -qm fixture

# -- --objects not belonging to the Image: a foreign vmlinux, a newer archive
mkdir "$w/foreign" "$w/newer"
cp -p "$tobj/vmlinux.a" "$w/foreign/vmlinux.a"
printf 'int main(void) { return 0; }\n' | cc -x c -Wl,--build-id=sha1 -o "$w/foreign/vmlinux" -
ln -s "$tobj/vmlinux" "$w/newer/vmlinux"
cp "$tobj/vmlinux.a" "$w/newer/vmlinux.a"
touch -d "@$(( $(date +%s) + 3600 ))" "$w/newer/vmlinux.a"

# -- a daily Image with the bare trial prefixes (no trailing space) appended
cp "$dimg" "$w/Image-bare"
printf 'xtrial panic reset:\000xpanic-test:\000' >> "$w/Image-bare"

pass=0 fail=0 MUSTPASS=
# case_ <name> <expect PASS|FAIL> <must-fail texts separated by | or -> args...
case_() {
	name=$1 want=$2 needle=$3 && shift 3
	if "$chk" "$@" > "$w/out" 2>&1; then
		got=PASS
	else
		rc=$?
		[ $rc -eq 1 ] && got=FAIL || got="ERROR($rc)"
	fi
	ok=1 miss=
	[ "$got" = "$want" ] || ok=0
	if [ "$want" = FAIL ] && [ "$needle" != - ]; then
		oldifs=$IFS
		IFS='|'
		for n in $needle; do
			grep -E '^FAIL' "$w/out" | grep -qF -- "$n" || { ok=0; miss="$miss [no FAIL: $n]"; }
		done
		IFS=$oldifs
	fi
	if [ -n "$MUSTPASS" ] && ! grep -E '^PASS' "$w/out" | grep -qF -- "$MUSTPASS"; then
		ok=0 miss="$miss [no PASS: $MUSTPASS]"
	fi
	if [ $ok -eq 1 ]; then
		pass=$((pass + 1))
		printf 'ok   %-62s %s %s\n' "$name" "$got" "$(tail -n1 "$w/out" | sed 's/^RESULT [A-Z]*: //')"
	else
		fail=$((fail + 1))
		printf 'BAD  %-62s got %s, want %s (%s)%s\n' "$name" "$got" "$want" "$needle" "$miss"
		grep -E '^(FAIL|ERROR)' "$w/out" | sed 's/^/     /'
	fi
	grep -E '^(FAIL|WAIVED)' "$w/out" | sed 's/^/       | /' | head -n 6
	[ -z "$MUSTPASS" ] || printf '       + PASS %s\n' "$MUSTPASS"
	MUSTPASS=
}

# daily (S1, S3)
case_ "daily build, daily-shaped DTB" PASS - $D $WAIVE \
	--mode daily --config "$dcfg" --image "$dimg" --dtb "$w/daily.dtb"
case_ "daily build, no waiver: S1 flags the cpuidle notifier" FAIL \
	"cpuidle-exynos9810.c" $D --mode daily --config "$dcfg" --image "$dimg" --dtb "$w/daily.dtb"
case_ "daily build, r13 trial DTB (trial-* properties)" FAIL \
	"no samsung,trial-* or crownlte,trial-* property" $D $WAIVE \
	--mode daily --config "$dcfg" --image "$dimg" --dtb "$dtb"
case_ "daily build, daily DTB + marker property" FAIL \
	"DTB: no samsung,trial-panic-reset property" $D $WAIVE \
	--mode daily --config "$dcfg" --image "$dimg" --dtb "$w/daily-marker.dtb"
case_ "daily build, marker+nonce DTB" FAIL \
	"DTB: no samsung,trial-panic-reset property|DTB: no /chosen crownlte,panic-test-nonce" $D $WAIVE \
	--mode daily --config "$dcfg" --image "$dimg" --dtb "$w/marker.dtb"
case_ "daily build, old node-form marker" FAIL "DTB: no node compatible samsung,trial-panic-reset" \
	$D $WAIVE --mode daily --config "$dcfg" --image "$dimg" --dtb "$w/nodeform.dtb"
case_ "daily config, trial Image (strings; archive is the daily one)" FAIL \
	"Image: no 'trial panic reset:' string|belongs to the checked Image" $D $WAIVE \
	--mode daily --config "$dcfg" --image "$timg" --dtb "$w/daily.dtb"
case_ "daily Image + bare 'trial panic reset:'/'panic-test:'" FAIL \
	"Image: no 'trial panic reset:' string|Image: no 'panic-test:' string" $D $WAIVE \
	--mode daily --config "$dcfg" --image "$w/Image-bare" --dtb "$w/daily.dtb"
case_ "trial config as daily (options set)" FAIL "# CONFIG_CROWNLTE_TRIAL_PANIC_RESET is not set" \
	$D $WAIVE --mode daily --config "$tcfg" --image "$dimg" --dtb "$w/daily.dtb"
# S1 source scan and --objects binding
case_ "S1: whitespace-form registrations (git fixture, all sources)" FAIL \
	"drivers/fix/ws1.c:7 &ws1_nb: priority 255|drivers/fix/ws2.c:6 &ws2_nb: priority 300" \
	--src "$w/srcfix" --mode daily --config "$dcfg" --image "$dimg" --dtb "$w/daily.dtb"
case_ "S1: --objects with a foreign vmlinux beside it" FAIL \
	"does not contain build-id" --src "$tree" --objects "$w/foreign/vmlinux.a" $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$dtb" \
	--pack "$w/pack-off" --expect-recovery-sha256 "$(sha "$w/pack-off")"
case_ "S1: --objects archive newer than its vmlinux" FAIL \
	"the archive is newer than" --src "$tree" --objects "$w/newer/vmlinux.a" $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$dtb" \
	--pack "$w/pack-off" --expect-recovery-sha256 "$(sha "$w/pack-off")"
MUSTPASS="belongs to the checked Image"
case_ "S1: --objects of the trial build with the trial Image" PASS - $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$dtb" \
	--pack "$w/pack-off" --expect-recovery-sha256 "$(sha "$w/pack-off")"
# trial (S2)
case_ "trial build, marker+nonce DTB, pack on/nonce, ledger" PASS - $T $WAIVE $L \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" \
	--pack "$w/pack-on" --expect-recovery-sha256 "$(sha "$w/pack-on")"
case_ "trial build, marker DTB without nonce, pack on/off" PASS - $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker-nononce.dtb" \
	--pack "$w/pack-nononce" --expect-recovery-sha256 "$(sha "$w/pack-nononce")"
case_ "trial build, nonce pack without --ledger-dir" FAIL "--ledger-dir not given" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" \
	--pack "$w/pack-on" --expect-recovery-sha256 "$(sha "$w/pack-on")"
case_ "trial build, nonce already in the ledger" FAIL "nonce $NONCE not reserved yet" $T $WAIVE \
	--ledger-dir "$w/ledger-used" \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" \
	--pack "$w/pack-on" --expect-recovery-sha256 "$(sha "$w/pack-on")"
MUSTPASS="manifest panic_reset 'off' = marker off"
case_ "trial: disabled first diag node, marker on the enabled second" FAIL \
	"diagnostic-restart node is available|only on the guard's available" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/dupdis.dtb" \
	--pack "$w/pack-dupdis" --expect-recovery-sha256 "$(sha "$w/pack-dupdis")"
MUSTPASS="manifest panic_reset 'off' = marker off"
case_ "trial: two enabled diag nodes, marker on the second" FAIL \
	"only on the guard's available" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/dup2.dtb" \
	--pack "$w/pack-dup2" --expect-recovery-sha256 "$(sha "$w/pack-dup2")"
case_ "trial: marker node reg with a second entry" FAIL "reg is exactly one entry" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/reg2.dtb" \
	--pack "$w/pack-reg2" --expect-recovery-sha256 "$(sha "$w/pack-reg2")"
case_ "trial: marker with a value" FAIL "is an empty boolean property" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/markerval.dtb" \
	--pack "$w/pack-markerval" --expect-recovery-sha256 "$(sha "$w/pack-markerval")"
MUSTPASS="manifest panic_reset 'off' = marker off"
case_ "trial: old node-form marker" FAIL "no node compatible samsung,trial-panic-reset" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/nodeform.dtb" \
	--pack "$w/pack-nodeform" --expect-recovery-sha256 "$(sha "$w/pack-nodeform")"
case_ "trial build, r13 DTB (no marker), pack off/off" PASS - $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$dtb" \
	--pack "$w/pack-off" --expect-recovery-sha256 "$(sha "$w/pack-off")"
case_ "trial build, r13 DTB, no --pack" FAIL "manifest checks: no --pack given" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$dtb"
case_ "trial build, marker DTB, manifest says off" FAIL "manifest panic_reset" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $L \
	--pack "$w/pack-lie" --expect-recovery-sha256 "$(sha "$w/pack-lie")"
case_ "trial build, marker DTB, wrong expected recovery hash" FAIL \
	"expected hash for run-trial.sh" $T $WAIVE $L \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" \
	--pack "$w/pack-on" --expect-recovery-sha256 "$(printf '%064d' 0)"
case_ "daily config + daily Image as trial with marker DTB" FAIL \
	"=> CONFIG_CROWNLTE_TRIAL_PANIC_RESET=y" $D $WAIVE $L \
	--mode trial --config "$dcfg" --image "$dimg" --dtb "$w/marker.dtb" \
	--pack "$w/pack-on" --expect-recovery-sha256 "$(sha "$w/pack-on")"
case_ "trial build, r13 DTB with the marker pack's manifest" FAIL "dtb_sha256" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$dtb" \
	--pack "$w/pack-on" --expect-recovery-sha256 "$(sha "$w/pack-on")"
# S4
case_ "S4: pack with boot.img and a .tar" FAIL "no .tar, .tar.md5 or boot.img" $T $WAIVE $L \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" \
	--pack "$w/pack-bad" --expect-recovery-sha256 "$(sha "$w/pack-bad")"
case_ "S4: recovery.img is a symlink" FAIL \
	"pack has recovery.img as a regular file (symlink)|points outside it" $T $WAIVE $L \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" \
	--pack "$w/pack-link" --expect-recovery-sha256 "$(sha "$w/pack-on")"
case_ "S4: packer build output, --allow-build-dirs" PASS - $T $WAIVE --allow-build-dirs \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker-nononce.dtb" \
	--pack "$w/pack-build" --expect-recovery-sha256 "$(sha "$w/pack-build")"
case_ "S4: packer build output without --allow-build-dirs" FAIL "extra: loader-build.log" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker-nononce.dtb" \
	--pack "$w/pack-build" --expect-recovery-sha256 "$(sha "$w/pack-build")"
case_ "S4: bad build output (dir log, outside link, .tar)" FAIL \
	"loader-build.log is a regular file (directory)|points outside it|no .tar" $T $WAIVE --allow-build-dirs \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker-nononce.dtb" \
	--pack "$w/pack-build-bad" --expect-recovery-sha256 "$(sha "$w/pack-build-bad")"
echo "selftest: $pass ok, $fail bad"
[ "$fail" -eq 0 ]
