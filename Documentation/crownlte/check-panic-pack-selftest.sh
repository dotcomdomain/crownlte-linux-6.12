#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# Self-test of check-panic-pack.sh on real builds plus generated fixtures.
#
#   check-panic-pack-selftest.sh <kernel tree>
#       <daily objdir> <daily .config> <daily Image>
#       <trial objdir> <trial .config> <trial Image>
#       <trial DTB without marker> <dtc> <validated recovery.img>
#
# An objdir holds the vmlinux of that build (the build dir, or a copy made
# with cp -p). The validated recovery.img (e.g. int16-sleepu-r15's) gives
# the parent header and the ramdisk, second and dt parts the packer keeps.
# Fixtures (in a private temporary directory, removed on exit; the boot
# images are sparse, ~35 MiB each on disk):
# DTBs with the marker property on the diagnostic-restart node and a
# /chosen nonce, a nonce only (P0a shape), a nonce outside /chosen, the
# marker on a node the kernel does not select, a bad reg, the old node
# form, a ramoops disabled, without or with an upper-case compatible,
# behind a second ramoops node, with record-size 0x8000, a shifted reg
# base or an extra flags property, bootargs with ramoops.mem_size,
# ramoops.mem-size, a quoted ramoops parameter, ramoops.mem_name with
# reserve_mem=, reserve_mem= alone or pstore.backend=, daily-shaped DTBs;
# Android boot images in the packer's layout (the parent's header and
# parts, partition length) whose loader carries the trial Image and every
# fixture DTB (or not), and eight with a fault (dt part past EOF, AOSP
# header_version, data after the trailer, wrong id, dirty padding, a
# zeroed kernel load address, one extra zero page, a changed ramdisk
# part); small packs right or wrong on
# purpose, one with FIFOs; a PC ledger copy; a git tree with
# whitespace-form restart registrations; a foreign vmlinux; the right
# vmlinux beside an older foreign archive; the trial vmlinux stripped three
# ways (an anchor by name, local symbols, .symtab; needs llvm-objcopy, or
# OBJCOPY=); a daily Image with bare trial strings appended.
# Every case states the expected result and, for a FAIL, the assertions
# that must fail ("|" separates several). MUSTPASS names an assertion that
# must also PASS. Each checker run is bounded by a timeout (a hang is BAD).
# The cpuidle-exynos9810 restart notifier (INT_MAX, waiver approved) is
# waived in every case but two, which show that S1 flags it.
set -eu
[ $# -eq 10 ] || { sed -n '4,9p' "$0"; exit 2; }
tree=$1 dobj=$2 dcfg=$3 dimg=$4 tobj=$5 tcfg=$6 timg=$7 dtb=$8 dtc=$9 vrec=${10}
here=$(cd "$(dirname "$0")" && pwd)
chk=$here/check-panic-pack.sh
w=$(mktemp -d "${TMPDIR:-/tmp}/panic-pack-selftest.XXXXXX")
trap 'rm -rf -- "$w"' EXIT
WAIVE="--waive drivers/cpuidle/cpuidle-exynos9810.c:e9810_restart_nb"
D="--src $tree --vmlinux $dobj/vmlinux"
T="--src $tree --vmlinux $tobj/vmlinux"
NONCE=0123456789abcdef
TMO=${SELFTEST_TIMEOUT:-300}

# -- DTB fixtures
"$dtc" -q -I dtb -O dts -o "$w/base.dts" "$dtb"
OBJCOPY=${OBJCOPY:-$(command -v llvm-objcopy-18 || command -v llvm-objcopy || echo llvm-objcopy)}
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
# P0a shape: no marker, a nonce
put("nonce-only", with_nonce(t))
# the nonce outside /chosen (on the diagnostic node)
put("nonce-diag", prop(mk, 'crownlte,panic-test-nonce = "%s"' % nonce))
# a disabled ramoops@fed10000
ro, n = re.subn(r"(\n\t*ramoops@fed10000 \{\n)", r'\1\t\t\tstatus = "disabled";\n', mk, count=1)
assert n == 1 and ro.count("ramoops@fed10000 {") == 1
put("ramoops-off", ro)
# ramoops@fed10000 without a compatible: Linux never instantiates it
RC = '\n\t\tramoops@fed10000 {\n\t\t\tcompatible = "ramoops";\n'
assert mk.count(RC) == 1
put("ramoops-nocompat", mk.replace(RC, '\n\t\tramoops@fed10000 {\n'))
# the compatible in another case: strcasecmp matches it
put("ramoops-case", mk.replace(RC, '\n\t\tramoops@fed10000 {\n\t\t\tcompatible = "RAMOOPS";\n'))
# a second available ramoops before it (that one probes, ours does not)
put("ramoops-two", mk.replace(RC, '\n\t\tramoops-first@fed08000 {\n\t\t\tcompatible = "ramoops";\n'
                              '\t\t\treg = <0x00 0xfed08000 0x8000>;\n\t\t};\n' + RC))
# a module-parameter ramoops instance in bootargs
BA = 'bootargs = "panic=30 '
assert mk.count(BA) == 1
put("ramoops-param", mk.replace(BA, 'bootargs = "ramoops.mem_size=0x8000 panic=30 '))
# the same with '-' (parameq() treats it as '_'), quoted, a named region,
# reserve_mem= alone, a pstore backend choice
put("ramoops-dash", mk.replace(BA, 'bootargs = "ramoops.mem-size=0x8000 panic=30 '))
put("ramoops-quoted", mk.replace(BA, 'bootargs = "\\"ramoops.mem_address=0xfed10000\\" panic=30 '))
put("ramoops-name", mk.replace(BA, 'bootargs = "ramoops.mem_name=oops reserve_mem=32K:4096:oops panic=30 '))
put("reserve-mem", mk.replace(BA, 'bootargs = "reserve-mem=32K:4096:oops panic=30 '))
put("pstore-backend", mk.replace(BA, 'bootargs = "pstore.backend=ramoops panic=30 '))
# ramoops properties other than the validated r13 node's
RS = "\t\t\trecord-size = <0x4000>;\n"
RR = "\t\t\treg = <0x00 0xfed10000 0x8000>;\n"
assert mk.count(RC + RR + RS) == 1
put("ramoops-rec", mk.replace(RC + RR + RS, RC + RR + "\t\t\trecord-size = <0x8000>;\n"))
put("ramoops-base", mk.replace(RC + RR, RC + "\t\t\treg = <0x00 0xfed11000 0x8000>;\n"))
put("ramoops-flags", mk.replace(RC + RR, RC + RR + "\t\t\tflags = <0x01>;\n"))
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
# a nonce outside /chosen in a daily-shaped DTB
put("daily-nonce", prop(dt, 'crownlte,panic-test-nonce = "%s"' % nonce))
PY
RAMOOPS_FIX="ramoops-nocompat ramoops-case ramoops-two ramoops-param ramoops-dash ramoops-quoted ramoops-name reserve-mem pstore-backend ramoops-rec ramoops-base ramoops-flags"
FIX="marker marker-nononce nonce-only nonce-diag ramoops-off $RAMOOPS_FIX dupdis dup2 reg2 markerval nodeform daily daily-marker daily-nonce"
for f in $FIX; do
	"$dtc" -q -I dts -O dtb -o "$w/$f.dtb" "$w/$f.dts"
done

# -- recovery images laid out as pack-rom-ram.py writes them: the parent's
#    Samsung v0 header (page 2048, dt_size at 40) with kernel_size and id
#    set, kernel (a loader carrying the blobs, as the shim build makes it),
#    the parent's ramdisk, second and dt parts, each page-padded,
#    SEANDROIDENFORCE, zeros to the partition length 68149248 (sparse), id
#    = SHA-1 of the parts. rec-all: the trial Image and every DTB above;
#    rec-nodtb: the Image only; rec-noblob: neither; rec-raw: no boot image.
#    Faults, each with the rec-all loader: rec-trunc (the file ends inside
#    the declared dt part), rec-v2 (an AOSP header_version 2 word at 40),
#    rec-tail (a byte after the trailer), rec-id (wrong id), rec-pad (data
#    in a part's page padding), rec-addr (kernel load address zeroed),
#    rec-page (one extra zero page), rec-rd (a changed ramdisk part, id
#    matching)
python3 -I - "$w" "$timg" "$dtb" "$vrec" $FIX <<'PY'
import hashlib, os, struct, sys
w, img, base, vrec, fix = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4], sys.argv[5:]
rd = lambda p: open(p, "rb").read()
PG, PART = 2048, 68149248
pad = lambda b: b + bytes(-len(b) % PG)
v = rd(vrec)
assert len(v) == PART and v[:8] == b"ANDROID!"
vhdr, pos, vparts = v[:PG], PG, []
for f in (8, 16, 24, 40):
    ln = struct.unpack_from("<I", v, f)[0]
    vparts.append(v[pos:pos + ln])
    pos += len(pad(vparts[-1]))
del v
def bootimg(name, blobs, fault=None):
    loader = b"".join(os.urandom(4096) + b for b in blobs) + os.urandom(4096)
    if fault == "pad" and not len(loader) % PG:
        loader += os.urandom(1)		# leave padding to corrupt
    parts = [loader] + vparts[1:]
    if fault == "rd":
        parts[1] = bytes(len(parts[1]))
    hdr = bytearray(vhdr)
    struct.pack_into("<I", hdr, 8, len(loader))
    if fault == "v2":
        struct.pack_into("<I", hdr, 40, 2)
    if fault == "addr":
        struct.pack_into("<I", hdr, 12, 0)
    h = hashlib.sha1()
    for i, p in enumerate(parts):
        if i != 3 or p:			# dt only if not empty
            h.update(p)
            h.update(struct.pack("<I", len(p)))
    hdr[576:608] = (os.urandom(20) if fault == "id" else h.digest()) + bytes(12)
    body = bytes(hdr) + b"".join(pad(p) for p in parts) + b"SEANDROIDENFORCE"
    if fault == "pad":		# a byte in the kernel part's page padding
        k = PG + len(loader)
        body = body[:k] + b"\1" + body[k + 1:]
    size = PART + (PG if fault == "page" else 0)
    if fault == "trunc":		# the file ends inside the dt part
        size = PG + sum(len(pad(p)) for p in parts[:3]) + 4096
        body = body[:size]
    with open("%s/%s.img" % (w, name), "wb") as f:
        f.write(body)
        f.truncate(size)		# zeros to the partition length, sparse
        if fault == "tail":
            f.seek(size - 100)
            f.write(b"\1")
dtbs = [rd(base)] + [rd("%s/%s.dtb" % (w, x)) for x in fix]
assert len(set(dtbs)) == len(dtbs)
all_ = [rd(img)] + dtbs
bootimg("rec-all", all_)
bootimg("rec-nodtb", [rd(img)])
bootimg("rec-noblob", [])
for f in ("trunc", "v2", "tail", "id", "pad", "addr", "page", "rd"):
    bootimg("rec-" + f, all_, f)
open(w + "/rec-raw.img", "wb").write(os.urandom(65536))
PY

# -- pack fixtures: mkpack <dir> <recovery image> <dtb> <panic_reset> <panic_test>
#    (recovery.img is a hard link: a regular file, shared to save space)
mkpack() {
	d=$w/$1 && rec=$w/$2.img && shift 2
	mkdir -p "$d"
	ln "$rec" "$d/recovery.img"
	python3 -I - "$d" "$timg" "$@" <<'PY'
import hashlib, json, sys
d, img, dtb, pr, pt = sys.argv[1:6]
h = lambda p: hashlib.sha256(open(p, "rb").read()).hexdigest()
json.dump({"recovery_sha256": h(d + "/recovery.img"),
           "daily_boot_sha256": "b" * 64,
           "panic_reset": pr, "panic_test": pt,
           "psci_compatible": ["arm,psci"],
           "parent_recovery_sha256": "a8198be0edb624a1a609538d4dab6e67ca47ca702dedf3e455e16ba5b009d8da",
           "recovery_bytes": 68149248,
           "Image_sha256": h(img), "dtb_sha256": h(dtb)},
          open(d + "/manifest.json", "w"), indent=1)
PY
}
mkpack pack-off rec-all "$dtb" off off
mkpack pack-on rec-all "$w/marker.dtb" on "$NONCE"
mkpack pack-lie rec-all "$w/marker.dtb" off off
mkpack pack-bad rec-all "$w/marker.dtb" on "$NONCE"
: > "$w/pack-bad/boot.img"
: > "$w/pack-bad/daily-boot.tar"
mkpack pack-dupdis rec-all "$w/dupdis.dtb" off off
mkpack pack-dup2 rec-all "$w/dup2.dtb" off off
mkpack pack-reg2 rec-all "$w/reg2.dtb" on off
mkpack pack-markerval rec-all "$w/markerval.dtb" on off
mkpack pack-nodeform rec-all "$w/nodeform.dtb" off off
mkpack pack-nononce rec-all "$w/marker-nononce.dtb" on off
mkpack pack-nonce rec-all "$w/nonce-only.dtb" off "$NONCE"
mkpack pack-nonce-diag rec-all "$w/nonce-diag.dtb" on off
mkpack pack-ramoops-off rec-all "$w/ramoops-off.dtb" on off
mkpack pack-noblob rec-noblob "$w/marker-nononce.dtb" on off
mkpack pack-nodtb rec-nodtb "$w/marker-nononce.dtb" on off
mkpack pack-raw rec-raw "$w/marker-nononce.dtb" on off
for f in trunc v2 tail id pad addr page rd; do
	mkpack pack-$f rec-$f "$w/marker-nononce.dtb" on off
done
for f in $RAMOOPS_FIX; do
	mkpack pack-$f rec-all "$w/$f.dtb" on off
done
# a right pack whose manifest names another parent and length
mkpack pack-mlie rec-all "$w/marker-nononce.dtb" on off
python3 -I - "$w/pack-mlie/manifest.json" <<'PY'
import json, sys
m = json.load(open(sys.argv[1]))
m["parent_recovery_sha256"], m["recovery_bytes"] = "c" * 64, 68151296
json.dump(m, open(sys.argv[1], "w"), indent=1)
PY
# recovery.img as a symlink to another pack's image (manifest hash matches)
mkdir "$w/pack-link"
ln -s ../pack-on/recovery.img "$w/pack-link/recovery.img"
cp "$w/pack-on/manifest.json" "$w/pack-link/manifest.json"
# FIFOs in place of manifest.json and recovery.img: must fail, not block
mkdir "$w/pack-fifo"
mkfifo "$w/pack-fifo/manifest.json" "$w/pack-fifo/recovery.img"
# packer build output: allowed shape, and a bad one
mkpack pack-build rec-all "$w/marker-nononce.dtb" on off
: > "$w/pack-build/loader-build.log"
mkdir "$w/pack-build/shim-out" "$w/pack-build/shim-src"
: > "$w/pack-build/shim-src/shim.c"
ln -s ../shim-src/shim.c "$w/pack-build/shim-out/shim.c"
mkpack pack-build-bad rec-all "$w/marker-nononce.dtb" on off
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

# -- --vmlinux not belonging to the Image; the right vmlinux beside an older
#    foreign archive (the archive is no input: S1 must still flag cpuidle)
mkdir "$w/foreign" "$w/older"
printf 'int main(void) { return 0; }\n' | cc -x c -Wl,--build-id=sha1 -o "$w/foreign/vmlinux" -
ln -s "$tobj/vmlinux" "$w/older/vmlinux"
printf 'int x;\n' | cc -x c -c -o "$w/older/x.o" -
ar rc "$w/older/vmlinux.a" "$w/older/x.o"
touch -d '2020-01-01' "$w/older/vmlinux.a"

# -- the trial vmlinux stripped (same build-id note): an anchor and the
#    cpuidle notifier stripped by name; all local symbols discarded; no
#    .symtab at all. Absent symbols must not count as "not linked".
mkdir "$w/strip1" "$w/stripx" "$w/stripall"
"$OBJCOPY" --strip-symbol=s3c2410wdt_restart --strip-symbol=e9810_restart_nb \
	"$tobj/vmlinux" "$w/strip1/vmlinux"
"$OBJCOPY" --discard-all "$tobj/vmlinux" "$w/stripx/vmlinux"
"$OBJCOPY" --strip-all "$tobj/vmlinux" "$w/stripall/vmlinux"

# -- a daily Image with the bare trial prefixes (no trailing space) appended
cp "$dimg" "$w/Image-bare"
printf 'xtrial panic reset:\000xpanic-test:\000' >> "$w/Image-bare"

pass=0 fail=0 MUSTPASS=
# case_ <name> <expect PASS|FAIL> <must-fail texts separated by | or -> args...
case_() {
	name=$1 want=$2 needle=$3 && shift 3
	if timeout -k 5 "$TMO" "$chk" "$@" > "$w/out" 2>&1; then
		got=PASS
	else
		rc=$?
		case $rc in
		1) got=FAIL ;;
		124|137) got="ERROR(timeout ${TMO}s)" ;;
		*) got="ERROR($rc)" ;;
		esac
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
		printf 'ok   %-66s %s %s\n' "$name" "$got" "$(tail -n1 "$w/out" | sed 's/^RESULT [A-Z]*: //')"
	else
		fail=$((fail + 1))
		printf 'BAD  %-66s got %s, want %s (%s)%s\n' "$name" "$got" "$want" "$needle" "$miss"
		grep -E '^(FAIL|ERROR)' "$w/out" | sed 's/^/     /'
	fi
	grep -E '^(FAIL|WAIVED)' "$w/out" | sed 's/^/       | /' | head -n 6
	[ -z "$MUSTPASS" ] || printf '       + PASS %s\n' "$MUSTPASS"
	MUSTPASS=
}
TP() {	# trial pack args: TP <pack>
	echo "--pack $w/$1 --expect-recovery-sha256 $(sha "$w/$1")"
}

# daily (S1, S3)
MUSTPASS="belongs to the checked Image"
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
	"DTB: no samsung,trial-panic-reset property|DTB: no crownlte,panic-test-nonce in any node" $D $WAIVE \
	--mode daily --config "$dcfg" --image "$dimg" --dtb "$w/marker.dtb"
case_ "daily build, daily DTB + nonce outside /chosen" FAIL \
	"DTB: no crownlte,panic-test-nonce in any node" $D $WAIVE \
	--mode daily --config "$dcfg" --image "$dimg" --dtb "$w/daily-nonce.dtb"
case_ "daily build, old node-form marker" FAIL "DTB: no node compatible samsung,trial-panic-reset" \
	$D $WAIVE --mode daily --config "$dcfg" --image "$dimg" --dtb "$w/nodeform.dtb"
case_ "daily config, trial Image (strings; vmlinux is the daily one)" FAIL \
	"Image: no 'trial panic reset:' string|belongs to the checked Image" $D $WAIVE \
	--mode daily --config "$dcfg" --image "$timg" --dtb "$w/daily.dtb"
case_ "daily Image + bare 'trial panic reset:'/'panic-test:'" FAIL \
	"Image: no 'trial panic reset:' string|Image: no 'panic-test:' string" $D $WAIVE \
	--mode daily --config "$dcfg" --image "$w/Image-bare" --dtb "$w/daily.dtb"
case_ "trial config as daily (options set)" FAIL "# CONFIG_CROWNLTE_TRIAL_PANIC_RESET is not set" \
	$D $WAIVE --mode daily --config "$tcfg" --image "$dimg" --dtb "$w/daily.dtb"
# S1 source scan and the --vmlinux binding
case_ "S1: whitespace-form registrations (git fixture, no --vmlinux)" FAIL \
	"drivers/fix/ws1.c:7 &ws1_nb: priority 255|drivers/fix/ws2.c:6 &ws2_nb: priority 300" \
	--src "$w/srcfix" --mode daily --config "$dcfg" --image "$dimg" --dtb "$w/daily.dtb"
case_ "S1: --vmlinux foreign to the Image" FAIL \
	"does not contain build-id" --src "$tree" --vmlinux "$w/foreign/vmlinux" $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$dtb" $(TP pack-off)
MUSTPASS="belongs to the checked Image"
case_ "S1: right vmlinux beside an older foreign archive, no waiver" FAIL \
	"&e9810_restart_nb: priority 2147483647 >= 255" \
	--src "$tree" --vmlinux "$w/older/vmlinux" \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$dtb" $(TP pack-off)
case_ "S1: --vmlinux is a FIFO (input type checked, no hang)" ERROR\(2\) - \
	--src "$tree" --vmlinux "$w/pack-fifo/manifest.json" $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$dtb" $(TP pack-off)
MUSTPASS="symbol table complete"
case_ "S1: --vmlinux of the trial build with the trial Image" PASS - $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$dtb" $(TP pack-off)
MUSTPASS="belongs to the checked Image"
case_ "S1: trial vmlinux, anchor + cpuidle notifier stripped, no waiver" FAIL \
	"anchor s3c2410wdt_restart missing|&e9810_restart_nb: priority 2147483647 >= 255" \
	--src "$tree" --vmlinux "$w/strip1/vmlinux" \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$dtb" $(TP pack-off)
case_ "S1: trial vmlinux, local symbols discarded" FAIL \
	"no local symbols (stripped)" --src "$tree" --vmlinux "$w/stripx/vmlinux" $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$dtb" $(TP pack-off)
case_ "S1: trial vmlinux, no .symtab" FAIL \
	"no .symtab" --src "$tree" --vmlinux "$w/stripall/vmlinux" $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$dtb" $(TP pack-off)
# trial (S2)
MUSTPASS="carries the checked DTB exactly once"
case_ "trial build, marker+nonce DTB, pack on/nonce, ledger" PASS - $T $WAIVE $L \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-on)
case_ "trial build, marker DTB without nonce, pack on/off" PASS - $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker-nononce.dtb" $(TP pack-nononce)
MUSTPASS="marker or nonce in the DTB => trial Image"
case_ "trial build, P0a shape (nonce, no marker), pack off/nonce" PASS - $T $WAIVE $L \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/nonce-only.dtb" $(TP pack-nonce)
case_ "P0a shape with the daily config and daily Image" FAIL \
	"marker or nonce in the DTB => trial config|marker or nonce in the DTB => trial Image" $D $WAIVE $L \
	--mode trial --config "$dcfg" --image "$dimg" --dtb "$w/nonce-only.dtb" $(TP pack-nonce)
case_ "P0a shape with the trial config and the daily Image" FAIL \
	"marker or nonce in the DTB => trial Image" $D $WAIVE $L \
	--mode trial --config "$tcfg" --image "$dimg" --dtb "$w/nonce-only.dtb" $(TP pack-nonce)
case_ "trial: nonce outside /chosen" FAIL "crownlte,panic-test-nonce only in /chosen" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/nonce-diag.dtb" $(TP pack-nonce-diag)
case_ "trial: ramoops@fed10000 disabled" FAIL "ramoops@fed10000 available" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/ramoops-off.dtb" $(TP pack-ramoops-off)
case_ "trial: ramoops@fed10000 without a compatible" FAIL "ramoops@fed10000 compatible \"ramoops\"" \
	$T $WAIVE --mode trial --config "$tcfg" --image "$timg" --dtb "$w/ramoops-nocompat.dtb" \
	$(TP pack-ramoops-nocompat)
MUSTPASS="ramoops@fed10000 compatible \"ramoops\" (RAMOOPS)"
case_ "trial: ramoops compatible \"RAMOOPS\" (strcasecmp)" PASS - $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/ramoops-case.dtb" $(TP pack-ramoops-case)
case_ "trial: a second available ramoops node first" FAIL "no other available node compatible" \
	$T $WAIVE --mode trial --config "$tcfg" --image "$timg" --dtb "$w/ramoops-two.dtb" \
	$(TP pack-ramoops-two)
PRM="no ramoops.*, pstore.* or reserve_mem= parameter"
for c in "ramoops-param|ramoops.mem_size=0x8000" "ramoops-dash|ramoops.mem-size=0x8000" \
	"ramoops-quoted|ramoops.mem_address=0xfed10000)" \
	"ramoops-name|ramoops.mem_name=oops reserve_mem=32K:4096:oops" \
	"reserve-mem|(reserve-mem=32K:4096:oops)" "pstore-backend|(pstore.backend=ramoops)"; do
	f=${c%%|*} t=${c#*|}
	case_ "trial: bootargs $t" FAIL "$PRM|$t" \
		$T $WAIVE --mode trial --config "$tcfg" --image "$timg" --dtb "$w/$f.dtb" $(TP pack-$f)
done
case_ "trial: ramoops record-size 0x8000" FAIL "ramoops record-size = 00004000, as in the validated r13 trial DTB (00008000)" \
	$T $WAIVE --mode trial --config "$tcfg" --image "$timg" --dtb "$w/ramoops-rec.dtb" $(TP pack-ramoops-rec)
case_ "trial: ramoops reg base 0xfed11000" FAIL "ramoops reg = 00000000fed1000000008000, as in the validated r13 trial DTB (00000000fed1100000008000)" \
	$T $WAIVE --mode trial --config "$tcfg" --image "$timg" --dtb "$w/ramoops-base.dtb" $(TP pack-ramoops-base)
case_ "trial: ramoops with a flags property" FAIL "ecc-size (flags)" \
	$T $WAIVE --mode trial --config "$tcfg" --image "$timg" --dtb "$w/ramoops-flags.dtb" $(TP pack-ramoops-flags)
case_ "trial build, nonce pack without --ledger-dir" FAIL "--ledger-dir not given" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-on)
case_ "trial build, nonce already in the ledger" FAIL "nonce $NONCE not reserved yet" $T $WAIVE \
	--ledger-dir "$w/ledger-used" \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-on)
MUSTPASS="manifest panic_reset 'off' = marker off"
case_ "trial: disabled first diag node, marker on the enabled second" FAIL \
	"diagnostic-restart node is available|only on the guard's available" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/dupdis.dtb" $(TP pack-dupdis)
MUSTPASS="manifest panic_reset 'off' = marker off"
case_ "trial: two enabled diag nodes, marker on the second" FAIL \
	"only on the guard's available" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/dup2.dtb" $(TP pack-dup2)
case_ "trial: marker node reg with a second entry" FAIL "reg is exactly one entry" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/reg2.dtb" $(TP pack-reg2)
case_ "trial: marker with a value" FAIL "is an empty boolean property" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/markerval.dtb" $(TP pack-markerval)
MUSTPASS="manifest panic_reset 'off' = marker off"
case_ "trial: old node-form marker" FAIL "no node compatible samsung,trial-panic-reset" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/nodeform.dtb" $(TP pack-nodeform)
case_ "trial build, r13 DTB (no marker), pack off/off" PASS - $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$dtb" $(TP pack-off)
case_ "trial build, r13 DTB, no --pack" FAIL "manifest checks: no --pack given" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$dtb"
case_ "trial build, marker DTB, manifest says off" FAIL "manifest panic_reset" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $L $(TP pack-lie)
case_ "trial build, marker DTB, wrong expected recovery hash" FAIL \
	"expected hash for run-trial.sh" $T $WAIVE $L \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" \
	--pack "$w/pack-on" --expect-recovery-sha256 "$(printf '%064d' 0)"
case_ "daily config + daily Image as trial with marker DTB" FAIL \
	"=> CONFIG_CROWNLTE_TRIAL_PANIC_RESET=y|carries the checked Image exactly once" $D $WAIVE $L \
	--mode trial --config "$dcfg" --image "$dimg" --dtb "$w/marker.dtb" $(TP pack-on)
case_ "trial build, r13 DTB with the marker pack's manifest" FAIL "dtb_sha256" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$dtb" $(TP pack-on)
# S4
case_ "S4: pack with boot.img and a .tar" FAIL "no .tar, .tar.md5 or boot.img" $T $WAIVE $L \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-bad)
case_ "S4: recovery.img is a symlink" FAIL \
	"pack has recovery.img as a regular file (symlink)|points outside it|is an Android boot image" \
	$T $WAIVE $L \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" \
	--pack "$w/pack-link" --expect-recovery-sha256 "$(sha "$w/pack-on")"
case_ "S4: manifest.json and recovery.img are FIFOs (no hang)" FAIL \
	"pack has manifest.json as a regular file (special file)|pack has recovery.img as a regular file (special file)|no special file in the pack" \
	$T $WAIVE --mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker-nononce.dtb" \
	--pack "$w/pack-fifo" --expect-recovery-sha256 "$(printf '%064d' 0)"
case_ "S4: recovery.img loader without the Image and the DTB" FAIL \
	"carries the checked Image exactly once|carries the checked DTB exactly once" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker-nononce.dtb" $(TP pack-noblob)
MUSTPASS="carries the checked Image exactly once"
case_ "S4: recovery.img loader with the Image but not the DTB" FAIL \
	"carries the checked DTB exactly once" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker-nononce.dtb" $(TP pack-nodtb)
case_ "S4: recovery.img is no Android boot image" FAIL \
	"is an Android boot image|carries the checked Image exactly once" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker-nononce.dtb" $(TP pack-raw)
case_ "S4: declared dt part past the end of the file (loader holds both blobs)" FAIL \
	"dt part (307200 bytes at" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker-nononce.dtb" $(TP pack-trunc)
case_ "S4: AOSP header_version 2 word at 40" FAIL "AOSP header_version 2" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker-nononce.dtb" $(TP pack-v2)
case_ "S4: data after SEANDROIDENFORCE" FAIL "is not all zero" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker-nononce.dtb" $(TP pack-tail)
case_ "S4: header id not the SHA-1 of the parts" FAIL "is not the SHA-1 of the parts" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker-nononce.dtb" $(TP pack-id)
case_ "S4: data in the kernel part's page padding" FAIL "kernel part: padding" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker-nononce.dtb" $(TP pack-pad)
case_ "S4: kernel load address zeroed" FAIL "header kernel_addr at 12 is 00000000" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker-nononce.dtb" $(TP pack-addr)
case_ "S4: one extra zero page" FAIL "file size 68151296, the packer writes exactly the partition length 68149248" \
	$T $WAIVE --mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker-nononce.dtb" $(TP pack-page)
case_ "S4: ramdisk part not the parent's (id matching)" FAIL "ramdisk part sha256" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker-nononce.dtb" $(TP pack-rd)
MUSTPASS="laid out as the packer writes it"
case_ "S4: manifest names another parent and length" FAIL \
	"manifest parent_recovery_sha256 is the validated parent|manifest recovery_bytes is the partition length" \
	$T $WAIVE --mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker-nononce.dtb" $(TP pack-mlie)
MUSTPASS="laid out as the packer writes it"
case_ "S4: packer build output, --allow-build-dirs" PASS - $T $WAIVE --allow-build-dirs \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker-nononce.dtb" $(TP pack-build)
case_ "S4: packer build output without --allow-build-dirs" FAIL "extra: loader-build.log" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker-nononce.dtb" $(TP pack-build)
case_ "S4: bad build output (dir log, outside link, .tar)" FAIL \
	"loader-build.log is a regular file (directory)|points outside it|no .tar" $T $WAIVE --allow-build-dirs \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker-nononce.dtb" $(TP pack-build-bad)
echo "selftest: $pass ok, $fail bad"
[ "$fail" -eq 0 ]
