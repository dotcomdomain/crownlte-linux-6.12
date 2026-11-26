#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# Self-test of check-panic-pack.sh on real builds plus generated fixtures.
#
#   check-panic-pack-selftest.sh <kernel tree>
#       <daily objdir> <daily .config> <daily Image>
#       <trial objdir> <trial .config> <trial Image>
#       <base trial DTB> <dtc> <r15 recovery.img> <shim git repo> <shim .config>
#
# An objdir holds the vmlinux of that build (the build dir, or a copy made
# with cp -p). The base trial DTB is the validated r13 DTB (09d59e45...),
# the r15 recovery.img the validated r15 pack's (4d2ec529...): the
# checker's two pinned references. The shim repo (crownlte-usi-reset-
# diagnostic, with commits bbea9590 and fa18bcf4) and its config
# (f2b33db7...) build real loaders: bbea9590 with the trial Image, the
# r15 ramdisk and the base DTB or a DTB padded to 65536 bytes (every
# fixture DTB is padded to that size, so its loader is the padded build
# with the DTB slot replaced; one second real build checks that), and the
# packer's older default shim fa18bcf4 (no bounce to BOOT). Needs
# aarch64-linux-gnu- (CROSS_COMPILE=).
# Fixtures (in a private temporary directory, removed on exit; the boot
# images are sparse, ~35 MiB each on disk):
# DTBs with the marker property on the diagnostic-restart node and a
# /chosen nonce, a nonce only (P0a shape), a nonce outside /chosen, the
# marker on a node the kernel does not select, a bad reg, the old node
# form, a ramoops disabled, without or with an upper-case compatible,
# behind a second ramoops node, with record-size 0x8000, a shifted reg
# base or an extra flags property, bootargs with ramoops.mem_size,
# ramoops.mem-size, a quoted ramoops parameter, ramoops.mem_name with
# reserve_mem=, reserve_mem= alone or pstore.backend=, /reserved-memory
# without ranges, a changed or an extra property in another node,
# bootargs twice (the first without no_console_suspend), no_console_suspend
# after "--", daily-shaped DTBs; a trial config with CMDLINE_FORCE;
# Android boot images in the packer's layout (the parent's header and
# parts, partition length) whose loader is the real shim build carrying
# the trial Image and each fixture DTB (or not), eight with a boot image
# fault (dt part past EOF, AOSP header_version, data after the trailer,
# wrong id, dirty padding, a zeroed kernel load address, one extra zero
# page, a changed ramdisk part) and five whose loader is not the bbea9590
# build (the real fa18bcf4 build, a NOPed call, a changed string, an ADRP
# pair aimed 8 bytes off, an unrelocated data pointer); small packs right
# or wrong on purpose (manifest shim_commit, ramdisk_sha256), one with
# FIFOs; a PC ledger copy; a git tree with whitespace-form restart
# registrations; a foreign vmlinux; the right vmlinux beside an older
# foreign archive; the trial vmlinux stripped three ways (an anchor by
# name, local symbols, .symtab; needs llvm-objcopy, or OBJCOPY=); a daily
# Image with bare trial strings appended; trial Images whose embedded
# config (IKCFG_ST gzip block, re-encoded to the same length) has
# CMDLINE_FORCE=y or BOOT_CONFIG=y, each in a pack whose loader is the
# bbea9590 build with that Image; a daily Image without the IKCFG block;
# configs that differ from the embedded one; a real bbea9590 loader built
# with the packer's default ramdisk (OLD_RAMDISK=, default
# /root/kernel-upgrade/diagnostic-init-delayed-ufs-20261016-build/
# diagnostic-initramfs.cpio.gz, 7703405b...) whose manifest records that
# ramdisk's own hash.
# Golden gates (A6 lead ruling): every trial fixture DTB is derived from the
# no-sleep variant of the base (its three sleep switches removed); an s2i
# DTB, the base as is (plan present), a partial removal, packs naming the
# other dtb_variant; Images whose banner hash is not --commit's or ends in
# -dirty, --commit at an older commit, a manifest kernel_commit that is not
# --commit; embedded configs with BLK_DEV_INITRD off or one random other
# =y option off (SELFTEST_SEED= repeats a pick); a base config that is not
# the pinned one. The Images must be built with CONFIG_LOCALVERSION_AUTO=y
# from a clean tree at COMMIT (default HEAD); BASE_CONFIG= names the
# validated base config (default int16-tools/ko-sleepu-r13/config).
# Step binding (impl review R7): a pack per A10.2 step in its own shape
# (with --step); valid packs built for another step (P0b checked as P0a, a
# marker-on pack named P0a, a no-sleep pack named or checked as P4, an s2i
# pack named P0b); manifest step missing, unknown or lower case; --step
# unknown, without --pack, on a daily check; a manifest nonce not the
# DTB's. Impl review R8: every trial pack case passes --step (the manifest's
# step, as the harness does) unless it tests --step itself; a valid pack
# without --step fails; another same-config trial Image (one byte off)
# fails the series' Image pin. pack-panic.py: its STEPS/VARIANTS/pinned
# hashes agree with the checker's, three checker mutants are refused,
# environment overrides and an unknown step are refused, another daily
# BOOT backup (not the pinned full sha256) and another trial Image are
# refused before building; end to end (copies publishing into the
# private directory, the trial Image and vmlinux copied): an always-failing
# checker and a SIGTERM to the generator during the checker leave no final
# dir, staging dir, /tmp dir, shim worktree or checker process, then a
# rerun with the same name publishes the pack (its manifest carries the
# pinned daily_boot_sha256) and one more is refused.
# Impl review R9: the shim is exported (git archive), so the shim
# repository's worktree list is the same after all pack-panic.py runs; a
# private and a staging directory that already exist under the name the
# generator's first mkdtemp candidate gives (each holding files, the
# staging one a recovery.img and a manifest.json) are left untouched by a
# failing run, which makes and removes its own under other names.
# Every case states the expected result and, for a FAIL, the assertions
# that must fail ("|" separates several). MUSTPASS names an assertion that
# must also PASS. Each checker run is bounded by a timeout (a hang is BAD).
# The cpuidle-exynos9810 restart notifier (INT_MAX, waiver approved) is
# waived in every case but two, which show that S1 flags it.
set -eu
[ $# -eq 12 ] || { sed -n '4,9p' "$0"; exit 2; }
tree=$1 dobj=$2 dcfg=$3 dimg=$4 tobj=$5 tcfg=$6 timg=$7 dtb=$8 dtc=$9 vrec=${10} shimrepo=${11} shimcfg=${12}
here=$(cd "$(dirname "$0")" && pwd)
chk=$here/check-panic-pack.sh
w=$(mktemp -d "${TMPDIR:-/tmp}/panic-pack-selftest.XXXXXX")
trap 'rm -rf -- "$w"' EXIT
WAIVE="--waive drivers/cpuidle/cpuidle-exynos9810.c:e9810_restart_nb"
BASE_CONFIG=${BASE_CONFIG:-/mnt/ssd/int16-tools/ko-sleepu-r13/config}
REFS="--base-dtb $dtb --ref-recovery $vrec --base-config $BASE_CONFIG"
rev=$(git -C "$tree" rev-parse --verify "${COMMIT:-HEAD}^{commit}")
SRC="--src $tree --commit $rev"
D="$SRC --vmlinux $dobj/vmlinux"
T0="$SRC --vmlinux $tobj/vmlinux"
T="$T0 --ledger-dir $w/ledger"
NONCE=0123456789abcdef
SHIM=bbea9590ba9bf57c673cee723e4e6817c08cdea7
OLDSHIM=fa18bcf482cb1e481f1d6ec2b0607e7189bdaa0a
TMO=${SELFTEST_TIMEOUT:-300}
CROSS_COMPILE=${CROSS_COMPILE:-aarch64-linux-gnu-}
OLD_RAMDISK=${OLD_RAMDISK:-/root/kernel-upgrade/diagnostic-init-delayed-ufs-20261016-build/diagnostic-initramfs.cpio.gz}
[ "$(sha256sum < "$OLD_RAMDISK" | cut -c1-64)" = 7703405bcaa52619c5f32e4acf82c674f7ea0565d6051c75464fe7d8ab4f71f9 ] ||
	{ echo "OLD_RAMDISK $OLD_RAMDISK is not the packer's default ramdisk 7703405b"; exit 2; }

# -- DTB fixtures
"$dtc" -q -I dtb -O dts -o "$w/base.dts" "$dtb"
OBJCOPY=${OBJCOPY:-$(command -v llvm-objcopy-18 || command -v llvm-objcopy || echo llvm-objcopy)}
python3 -I - "$w" "$NONCE" <<'PY'
import re, sys
w, nonce = sys.argv[1:]
t0 = open(w + "/base.dts").read()
def drop(text, p):			# remove the one property p
    text, n = re.subn(r"\n\t*%s( = [^;]*)?;" % re.escape(p), "", text)
    assert n == 1, p
    return text
# A10 no-sleep: every fixture below starts from it; s2i: only the plan off
PLAN, CHG, USBH = "samsung,trial-sleep-plan", "samsung,trial-suspend-on-charger", "samsung,trial-deep-on-usb-host"
t = drop(drop(drop(t0, PLAN), CHG), USBH)
s2 = drop(t0, PLAN)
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
def sub1(text, old, new):
    assert text.count(old) == 1, old
    return text.replace(old, new)
mk0 = prop(t, "samsung,trial-panic-reset")
mk = with_nonce(mk0)			# the good trial DTB (no-sleep, marker, nonce)
put("marker", mk)
put("marker-nononce", mk0)
# P0a shape: no marker, a nonce
put("nonce-only", with_nonce(t))
# the s2i variant; the base as is (the unattended plan); a partial removal
# (the plan and the charger switch off, deep with a USB host kept)
put("s2i", with_nonce(prop(s2, "samsung,trial-panic-reset")))
put("plain", with_nonce(prop(t0, "samsung,trial-panic-reset")))
put("partial", with_nonce(prop(drop(drop(t0, PLAN), CHG), "samsung,trial-panic-reset")))
# the nonce outside /chosen (on the diagnostic node)
put("nonce-diag", prop(mk0, 'crownlte,panic-test-nonce = "%s"' % nonce))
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
# /reserved-memory without ranges: arm64 cannot translate ramoops's reg
RM = "reserved-memory {\n\t\t#address-cells = <0x02>;\n\t\t#size-cells = <0x01>;\n\t\tranges;\n"
put("noranges", sub1(mk, RM, RM.replace("\t\tranges;\n", "")))
# a changed and an extra property in a node no specific check looks at
ECT = "ect-table@a0000000 {\n\t\t\treg = <0x00 0xa0000000 0x32000>;\n"
put("chgprop", sub1(mk, ECT, ECT.replace("0x32000", "0x33000")))
put("extraprop", sub1(mk, ECT, ECT + "\t\t\tfoo,extra;\n"))
# no_console_suspend after "--": an argument for init, not the kernel
BAFULL = 'bootargs = "panic=30 ro sched_verbose no_console_suspend firmware_class.path=/vendor/firmware";'
put("dashdash", sub1(mk, BAFULL, 'bootargs = "panic=30 ro sched_verbose '
                     'firmware_class.path=/vendor/firmware -- no_console_suspend";'))
# the superseded node form; a disabled first node (the kernel selects it,
# so no guard and no route); two enabled nodes, the marker on the second
put("dupdis", before(mk, "\tdiagnostic-restart-shadow@14060000 {\n\t\tcompatible = %s;\n"
                     "\t\treg = <0x00 0x14060000 0x4000>;\n\t\tstatus = \"disabled\";\n\t};\n" % COMPAT))
put("dup2", before(mk, "\tdiagnostic-restart-first@14060000 {\n\t\tcompatible = %s;\n"
                   "\t\treg = <0x00 0x14060000 0x4000>;\n\t};\n" % COMPAT))
# the selected node with the marker and a second reg entry
r2, n = re.subn(r"(diagnostic-restart@14060000 \{\n(?:\t\t[^\n]*\n)*?\t\treg = <0x00 0x14060000 0x4000)>;",
                r"\1 0x00 0x14070000 0x1000>;", mk, count=1)
assert n == 1
put("reg2", r2)
# a valued marker (not an empty boolean)
put("markerval", with_nonce(prop(t, "samsung,trial-panic-reset = <0x01>")))
put("nodeform", with_nonce(after_root(t, '\n\ttrial-panic-reset@14060000 {\n\t\tcompatible = '
                           '"samsung,trial-panic-reset";\n\t\treg = <0x00 0x14060000 0x4000>;\n\t};\n')))
# daily-shaped: no samsung,trial-* / crownlte,trial-* property
dt, n = re.subn(r"\n\t*(samsung|crownlte),trial-[\w-]+( = [^;]*)?;", "", t0)
assert n > 0
put("daily", dt)
put("daily-marker", prop(dt, "samsung,trial-panic-reset"))
# a nonce outside /chosen in a daily-shaped DTB
put("daily-nonce", prop(dt, 'crownlte,panic-test-nonce = "%s"' % nonce))
PY
RAMOOPS_FIX="ramoops-nocompat ramoops-case ramoops-two ramoops-param ramoops-dash ramoops-quoted ramoops-name reserve-mem pstore-backend ramoops-rec ramoops-base ramoops-flags"
GOLD_FIX="noranges chgprop extraprop dashdash"
FIX="marker marker-nononce nonce-only s2i plain partial nonce-diag ramoops-off $RAMOOPS_FIX $GOLD_FIX dupdis dup2 reg2 markerval nodeform daily daily-marker daily-nonce"
for f in $FIX; do
	"$dtc" -q -I dts -O dtb -o "$w/$f.dtb" "$w/$f.dts"
done
# bootargs twice in /chosen (dtc refuses that, so the blob is edited): the
# first, which the kernel uses, without no_console_suspend; then every
# fixture DTB padded to 65536 bytes (totalsize; free space at the end)
python3 -I - "$w" $FIX <<'PY'
import struct, sys
w, fix = sys.argv[1], sys.argv[2:]
d = bytearray(open(w + "/marker.dtb", "rb").read())
tot, off_st, off_str = struct.unpack_from(">III", d, 4)
sz_st = struct.unpack_from(">I", d, 36)[0]
assert off_str >= off_st + sz_st
p, depth, at = off_st, 0, None
while True:
    tag = struct.unpack_from(">I", d, p)[0]
    p += 4
    if tag == 1:
        z = d.index(b"\0", p)
        name = bytes(d[p:z])
        depth += 1
        chosen = depth == 2 and name == b"chosen"
        p = (z + 1 + 3) & ~3
    elif tag == 2:
        depth -= 1
    elif tag == 3:
        ln, no = struct.unpack_from(">II", d, p)
        nm = d[off_str + no:d.index(b"\0", off_str + no)]
        if chosen and depth == 2 and nm == b"bootargs":
            at, val, nameoff = p - 4, bytes(d[p + 8:p + 8 + ln]), no
            break
        p = (p + 8 + ln + 3) & ~3
    elif tag == 9:
        break
assert at is not None and b" no_console_suspend" in val
v = val.replace(b" no_console_suspend", b"")
rec = struct.pack(">III", 3, len(v), nameoff) + v + bytes(-len(v) % 4)
d[at:at] = rec
struct.pack_into(">I", d, 4, tot + len(rec))
struct.pack_into(">I", d, 12, off_str + len(rec))
struct.pack_into(">I", d, 36, sz_st + len(rec))
open(w + "/dupba.dtb", "wb").write(d)
for f in fix + ["dupba"]:
    b = bytearray(open("%s/%s.dtb" % (w, f), "rb").read())
    assert len(b) <= 65536, f
    struct.pack_into(">I", b, 4, 65536)
    open("%s/%s.dtb" % (w, f), "wb").write(b + bytes(65536 - len(b)))
PY

# -- real loaders: shim bbea9590 (base DTB; marker; nonce-only to show the
#    slot replacement equals a real build), shim fa18bcf4 (marker); the r15
#    ramdisk comes out of the r15 loader
python3 -I - "$vrec" "$w/ramdisk" <<'PY'
import hashlib, struct, sys
d = open(sys.argv[1], "rb").read()
L = d[2048:2048 + struct.unpack_from("<I", d, 8)[0]]
rd = L[33792000:33792000 + 404127]
assert hashlib.sha256(rd).hexdigest() == "2ff23fe1a0b7983ebd17c5b71cbd54d76b655937f75928f7c0cf86aa26a80a37"
open(sys.argv[2], "wb").write(rd)
PY
shim() {	# shim <commit> <dtb> <out loader> [<ramdisk>]
	o=$w/shim-$(basename "$3") rdp=${4:-$w/ramdisk}
	mkdir -p "$o/src" "$o/out"
	git -C "$shimrepo" archive "$1" | tar -x -C "$o/src"
	git -C "$shimrepo" ls-tree -r --name-only "$1" | sed -n 's,/[^/]*$,,p' | sort -u |
		while read -r d; do mkdir -p "$o/out/$d"; done
	cp "$shimcfg" "$o/out/.config"
	if ! make -s -C "$o/src" O="$o/out" ARCH=aarch64 CROSS_COMPILE="$CROSS_COMPILE" CFLAGS_KERNEL=-Werror \
		KERNEL_PATH="$timg" DT_PATH="$2" RAMDISK_PATH="$rdp" -j1 < /dev/null > "$o/build.log" 2>&1; then
		tail -n 20 "$o/build.log"
		exit 1
	fi
	cp "$o/out/uniLoader" "$3"
	rm -rf -- "$o"
}
shim $SHIM "$dtb" "$w/L-base"
shim $SHIM "$w/marker.dtb" "$w/L-pad"
shim $SHIM "$w/nonce-only.dtb" "$w/L-pad2"
shim $OLDSHIM "$w/marker.dtb" "$w/L-old"
# the right shim and blobs but the packer's default (delayed-UFS) ramdisk
shim $SHIM "$w/marker.dtb" "$w/L-oldrd" "$OLD_RAMDISK"

# -- Images whose embedded config is not the build's: the trial Image with
#    the IKCFG_ST gzip member replaced by one of the same length (an
#    FCOMMENT pads it; section comment lines are dropped if needed) holding
#    CMDLINE_FORCE=y, BOOT_CONFIG=y, "# CONFIG_BLK_DEV_INITRD is not set"
#    or one random other =y option (not allowlisted) not set; the daily
#    Image with no IKCFG block; the trial Image with its banners' hash
#    changed (first digit) or "-dirty" appended to their release
python3 -I - "$timg" "$dimg" "$w" "${SELFTEST_SEED:-}" <<'PY'
import random, re, struct, sys, zlib
timg, dimg, w, seed = sys.argv[1:]
I = open(timg, "rb").read()
assert I.count(b"IKCFG_ST") == 1 and I.count(b"IKCFG_ED") == 1
s = I.index(b"IKCFG_ST") + 8
z = zlib.decompressobj(31)
cfg = z.decompress(I[s:])
n = len(I) - s - len(z.unused_data)
assert z.eof and I[s + n:s + n + 8] == b"IKCFG_ED"
def gz(text):
    c = zlib.compressobj(9, zlib.DEFLATED, -15)
    d = c.compress(text) + c.flush()
    k = n - 10 - 1 - len(d) - 8
    if k < 0:
        return None
    return b"\x1f\x8b\x08\x10" + bytes(4) + b"\x02\x03" + b"x" * k + b"\0" + d + \
        struct.pack("<II", zlib.crc32(text), len(text) & 0xffffffff)
seed = int(seed) if seed else random.SystemRandom().randrange(1 << 32)
ALLOW = (b"CROWNLTE_TRIAL_PANIC_RESET", b"CROWNLTE_PANIC_TEST", b"LOCALVERSION_AUTO")
cands = [l for l in cfg.split(b"\n") if re.fullmatch(rb"CONFIG_\w+=y", l) and l[7:-2] not in ALLOW]
pick = random.Random(seed).choice(cands)
assert cfg.count(b"\n" + pick + b"\n") == 1
open(w + "/rand-sym", "w").write(pick[7:-2].decode())
print("selftest: random config change: SELFTEST_SEED=%d, %s -> not set" % (seed, pick.decode()))
for name, old, new in (("force", b"\nCONFIG_CMDLINE=\"\"\n", b"\nCONFIG_CMDLINE=\"\"\nCONFIG_CMDLINE_FORCE=y\n"),
                       ("bootconfig", b"\n# CONFIG_BOOT_CONFIG is not set\n", b"\nCONFIG_BOOT_CONFIG=y\n"),
                       ("initrd", b"\nCONFIG_BLK_DEV_INITRD=y\n", b"\n# CONFIG_BLK_DEV_INITRD is not set\n"),
                       ("rand", b"\n" + pick + b"\n", b"\n# " + pick[:-2] + b" is not set\n")):
    assert cfg.count(old) == 1, name
    t = cfg.replace(old, new)
    blob = gz(t)
    if blob is None:
        t = b"\n".join(l for l in t.split(b"\n") if not l.startswith(b"#") or l.startswith(b"# CONFIG_"))
        blob = gz(t)
    assert blob is not None and len(blob) == n
    J = I[:s] + blob + I[s + n:]
    assert len(J) == len(I)
    z = zlib.decompressobj(31)
    assert z.decompress(J[s:]) == t and z.eof and z.unused_data[:8] == b"IKCFG_ED"
    open("%s/Image-%s" % (w, name), "wb").write(J)
D = open(dimg, "rb").read()
open(w + "/Image-noik", "wb").write(D.replace(b"IKCFG_ST", b"IKCFG_XX"))
rels = set(re.findall(rb"Linux version (\S+) \(", I))
assert len(rels) == 1
rel = rels.pop()
m = re.fullmatch(rb"(.*-g)([0-9a-f]{12})", rel)
assert m, rel
h = m.group(2)
other = m.group(1) + (b"1" if h[:1] == b"0" else b"0") + h[1:]
for name, new in (("banner", other), ("dirty", rel + b"-dirty")):
    J = I.replace(b"Linux version " + rel + b" (", b"Linux version " + new + b" (")
    assert J != I
    open("%s/Image-%s" % (w, name), "wb").write(J)
# another trial build of the same commit and config (R8, A10: one trial
# Image per series): same banner and embedded config, another hash (its
# last byte, past the IKCFG block and the banners, flipped)
assert s + n + 8 < len(I) - 1 and I.rindex(b"Linux version ") < len(I) - 1
J = bytearray(I)
J[-1] ^= 0xff
open(w + "/Image-other", "wb").write(J)
PY

# -- recovery images laid out as pack-rom-ram.py writes them: the parent's
#    Samsung v0 header (page 2048, dt_size at 40) with kernel_size and id
#    set, kernel (the loader), the parent's ramdisk, second and dt parts,
#    each page-padded, SEANDROIDENFORCE, zeros to the partition length
#    68149248 (sparse), id = SHA-1 of the parts. rec-<fixture>: L-pad with
#    that DTB in the DTB slot; rec-base: L-base; rec-nodtb: the daily DTB
#    in the slot; rec-noblob: the Image slot zeroed too; rec-raw: no boot
#    image. Boot image faults, each on rec-marker's loader:
#    rec-trunc (the file ends inside the declared dt part), rec-v2 (an AOSP
#    header_version 2 word at 40), rec-tail (a byte after the trailer),
#    rec-id (wrong id), rec-pad (data in a part's page padding), rec-addr
#    (kernel load address zeroed), rec-page (one extra zero page), rec-rd
#    (a changed ramdisk part, id matching). Loader faults: rec-oldshim
#    (L-old), rec-nop (a BL in the text NOPed), rec-str (a byte of the
#    "welcome to uniLoader" string), rec-adrp (an ADRP+ADD pair's ADD
#    immediate + 8), rec-ptr (a data pointer + 8).
python3 -I - "$w" "$timg" "$vrec" $FIX dupba <<'PY'
import hashlib, os, re, struct, sys
w, img, vrec, fix = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4:]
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
I = rd(img)
D0 = (45056 + len(I) + 4095) // 4096 * 4096	# .dtb ALIGN(4096) after the Image
Lpad, Lpad2 = rd(w + "/L-pad"), rd(w + "/L-pad2")
def slot(L, dtb):
    assert len(dtb) == 65536
    return L[:D0] + dtb + L[D0 + 65536:]
# the slot replacement is the real build (but the date)
a, b = slot(Lpad, rd(w + "/nonce-only.dtb")), Lpad2
dif = [i for i in range(len(a)) if a[i] != b[i]] if len(a) == len(b) else None
assert dif is not None and (not dif or dif[-1] - dif[0] < 19), dif and dif[:4]
assert Lpad[45056:45056 + len(I)] == I and Lpad[D0:D0 + 65536] == rd(w + "/marker.dtb")
def bootimg(name, loader, fault=None):
    parts = [loader] + vparts[1:]
    if fault == "pad" and not len(loader) % PG:
        raise SystemExit("loader is page aligned")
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
for x in fix:
    if not x.startswith("daily"):
        bootimg("rec-" + x, slot(Lpad, rd("%s/%s.dtb" % (w, x))))
bootimg("rec-base", rd(w + "/L-base"))
nodtb = slot(Lpad, rd(w + "/daily.dtb"))
bootimg("rec-nodtb", nodtb)
bootimg("rec-noblob", nodtb[:45056] + bytes(len(I)) + nodtb[45056 + len(I):])
for f in ("trunc", "v2", "tail", "id", "pad", "addr", "page", "rd"):
    bootimg("rec-" + f, Lpad, f)
open(w + "/rec-raw.img", "wb").write(os.urandom(65536))
# the bbea9590 build with an Image whose embedded config was changed (same
# length: only the Image slot differs); with the packer's default ramdisk
for x in ("force", "bootconfig", "initrd", "rand"):
    J = rd("%s/Image-%s" % (w, x))
    assert len(J) == len(I)
    bootimg("rec-cfg" + x, Lpad[:45056] + J + Lpad[45056 + len(J):])
bootimg("rec-oldrd", rd(w + "/L-oldrd"))
# loaders that are not the bbea9590 build of these blobs
bootimg("rec-oldshim", rd(w + "/L-old"))
words = list(struct.unpack("<%dI" % (45056 // 4), Lpad[:45056]))
def patched(i, w_):
    return Lpad[:i * 4] + struct.pack("<I", w_) + Lpad[i * 4 + 4:]
bl = [i for i, x in enumerate(words) if x & 0xfc000000 == 0x94000000]
bootimg("rec-nop", patched(bl[len(bl) // 2], 0xd503201f))
k = Lpad.rindex(b"welcome to uniLoader")
bootimg("rec-str", Lpad[:k] + b"W" + Lpad[k + 1:])
pair = next(i for i in range(len(words) - 1) if words[i] & 0x9f000000 == 0x90000000 and
            words[i + 1] & 0xffc00000 == 0x91000000 and (words[i + 1] >> 5) & 31 == words[i] & 31
            and (words[i + 1] >> 10) & 0xfff < 0xff0)
bootimg("rec-adrp", patched(pair + 1, words[pair + 1] + (8 << 10)))
tail = len(Lpad) - 2448 - 16
ptr = next(p for p in range(tail, tail + 2448, 8)
           if 0x87000000 <= struct.unpack_from("<Q", Lpad, p)[0] < 0x8f000000)
bootimg("rec-ptr", Lpad[:ptr] + struct.pack("<Q", struct.unpack_from("<Q", Lpad, ptr)[0] + 8) + Lpad[ptr + 8:])
PY
rm -f -- "$w/L-pad2"

# -- pack fixtures: mkpack <dir> <recovery image> <dtb> <panic_reset> <panic_test>
#    (recovery.img is a hard link: a regular file, shared to save space);
#    MK_IMG= / MK_RD= name another Image / ramdisk for the manifest hashes,
#    MK_VAR= the dtb_variant (default no-sleep); kernel_commit is $rev;
#    MK_STEP= the step (default: P4 for s2i, else P0b if panic_reset is on,
#    else P0a; "-" leaves the key out); panic_test_nonce is $NONCE
mkpack() {
	d=$w/$1 && rec=$w/$2.img && shift 2
	mkdir -p "$d"
	ln "$rec" "$d/recovery.img"
	python3 -I - "$d" "${MK_IMG:-$timg}" "${MK_RD:-$w/ramdisk}" "$SHIM" "${MK_VAR:-no-sleep}" "$rev" \
		"${MK_STEP:-}" "$NONCE" "$@" <<'PY'
import hashlib, json, sys
d, img, ramdisk, shim, var, kc, step, nonce, dtb, pr, pt = sys.argv[1:12]
h = lambda p: hashlib.sha256(open(p, "rb").read()).hexdigest()
step = step or ("P4" if var == "s2i" else "P0b" if pr == "on" else "P0a")
m = {"step": step} if step != "-" else {}
json.dump(dict(m, **{"recovery_sha256": h(d + "/recovery.img"),
           "daily_boot_sha256": "b" * 64, "panic_test_nonce": nonce,
           "panic_reset": pr, "panic_test": pt, "dtb_variant": var, "kernel_commit": kc,
           "psci_compatible": ["arm,psci"],
           "parent_recovery_sha256": "a8198be0edb624a1a609538d4dab6e67ca47ca702dedf3e455e16ba5b009d8da",
           "recovery_bytes": 68149248, "shim_commit": shim,
           "Image_sha256": h(img), "dtb_sha256": h(dtb), "ramdisk_sha256": h(ramdisk)}),
          open(d + "/manifest.json", "w"), indent=1)
PY
}
mset() {	# mset <pack> <key> <value>: change one manifest field
	python3 -I - "$w/$1/manifest.json" "$2" "$3" <<'PY'
import json, sys
p, k, v = sys.argv[1:]
m = json.load(open(p))
m[k] = int(v) if v.isdigit() else v
json.dump(m, open(p, "w"), indent=1)
PY
}
mkpack pack-off rec-base "$dtb" off off
# A10 variants: s2i right and named no-sleep; no-sleep named s2i; the base
# as is (plan present) and a partial removal; kernel_commit not --commit
MK_VAR=s2i
mkpack pack-s2i rec-s2i "$w/s2i.dtb" on on
mkpack pack-plain rec-plain "$w/plain.dtb" on on
mkpack pack-marker-s2iname rec-marker "$w/marker.dtb" on on
MK_VAR=
mkpack pack-s2i-nsname rec-s2i "$w/s2i.dtb" on on
mkpack pack-partial rec-partial "$w/partial.dtb" on on
mkpack pack-kc rec-marker "$w/marker.dtb" on on
oldrev=$(git -C "$tree" rev-parse --verify "80f45b2f3^{commit}")
mset pack-kc kernel_commit "$oldrev"
mkpack pack-on rec-marker "$w/marker.dtb" on on
mkpack pack-lie rec-marker "$w/marker.dtb" off on
mkpack pack-bad rec-marker "$w/marker.dtb" on on
: > "$w/pack-bad/boot.img"
: > "$w/pack-bad/daily-boot.tar"
mkpack pack-dupdis rec-dupdis "$w/dupdis.dtb" off on
mkpack pack-dup2 rec-dup2 "$w/dup2.dtb" off on
mkpack pack-reg2 rec-reg2 "$w/reg2.dtb" on on
mkpack pack-markerval rec-markerval "$w/markerval.dtb" on on
mkpack pack-nodeform rec-nodeform "$w/nodeform.dtb" off on
mkpack pack-nononce rec-marker-nononce "$w/marker-nononce.dtb" on off
mkpack pack-nonce rec-nonce-only "$w/nonce-only.dtb" off on
mkpack pack-nonce-diag rec-nonce-diag "$w/nonce-diag.dtb" on off
mkpack pack-ramoops-off rec-ramoops-off "$w/ramoops-off.dtb" on on
mkpack pack-dupba rec-dupba "$w/dupba.dtb" on on
mkpack pack-noblob rec-noblob "$w/marker.dtb" on on
mkpack pack-nodtb rec-nodtb "$w/marker.dtb" on on
mkpack pack-raw rec-raw "$w/marker.dtb" on on
for f in trunc v2 tail id pad addr page rd oldshim nop str adrp ptr; do
	mkpack pack-$f rec-$f "$w/marker.dtb" on on
done
for f in $RAMOOPS_FIX $GOLD_FIX; do
	mkpack pack-$f rec-$f "$w/$f.dtb" on on
done
# a right pack whose manifest names another parent and length; another
# shim commit (the packer's default); another ramdisk
mkpack pack-mlie rec-marker "$w/marker.dtb" on on
mset pack-mlie parent_recovery_sha256 "$(printf '%064d' 0 | tr 0 c)"
mset pack-mlie recovery_bytes 68151296
mkpack pack-oldcommit rec-marker "$w/marker.dtb" on on
mset pack-oldcommit shim_commit $OLDSHIM
mkpack pack-rdlie rec-marker "$w/marker.dtb" on on
mset pack-rdlie ramdisk_sha256 "$(printf '%064d' 0 | tr 0 d)"
# the packer's default ramdisk in a real loader, its own hash in the manifest
MK_RD=$OLD_RAMDISK
mkpack pack-oldrd rec-oldrd "$w/marker.dtb" on on
MK_RD=
# Images whose embedded config sets CMDLINE_FORCE / BOOT_CONFIG
for f in force bootconfig initrd rand; do
	MK_IMG=$w/Image-$f
	mkpack pack-cfg$f rec-cfg$f "$w/marker.dtb" on on
done
MK_IMG=
# recovery.img as a symlink to another pack's image (manifest hash matches)
mkdir "$w/pack-link"
ln -s ../pack-on/recovery.img "$w/pack-link/recovery.img"
cp "$w/pack-on/manifest.json" "$w/pack-link/manifest.json"
# FIFOs in place of manifest.json and recovery.img: must fail, not block
mkdir "$w/pack-fifo"
mkfifo "$w/pack-fifo/manifest.json" "$w/pack-fifo/recovery.img"
# packer build output: allowed shape, and a bad one
mkpack pack-build rec-marker "$w/marker.dtb" on on
: > "$w/pack-build/loader-build.log"
mkdir "$w/pack-build/shim-out" "$w/pack-build/shim-src"
: > "$w/pack-build/shim-src/shim.c"
ln -s ../shim-src/shim.c "$w/pack-build/shim-out/shim.c"
mkpack pack-build-bad rec-marker "$w/marker.dtb" on on
mkdir "$w/pack-build-bad/loader-build.log" "$w/pack-build-bad/shim-out" "$w/pack-build-bad/shim-src"
ln -s /etc/hostname "$w/pack-build-bad/shim-out/host"
: > "$w/pack-build-bad/shim-src/recovery.tar"
# A10.2 steps (R7): every step in its own shape; packs of a valid shape
# built for the wrong step; manifest step missing, unknown, lower case; a
# manifest nonce that is not the DTB's
for s in P0a P0x P8; do
	MK_STEP=$s
	mkpack pack-step-$s rec-nonce-only "$w/nonce-only.dtb" off on
done
for s in P0b N1 N2 P1; do
	MK_STEP=$s
	mkpack pack-step-$s rec-marker "$w/marker.dtb" on on
done
MK_STEP=P4 MK_VAR=s2i
mkpack pack-step-P4 rec-s2i "$w/s2i.dtb" on on
mkpack pack-step-P4-s2iname rec-marker "$w/marker.dtb" on on
MK_VAR=
mkpack pack-step-P4-nosleep rec-marker "$w/marker.dtb" on on
MK_STEP=P0a
mkpack pack-step-P0a-onpack rec-marker "$w/marker.dtb" on on
mkpack pack-step-P0a-offname rec-marker "$w/marker.dtb" off on
MK_STEP=P0b
mkpack pack-step-P0b-s2i rec-s2i "$w/s2i.dtb" on on
MK_STEP=-
mkpack pack-step-none rec-marker "$w/marker.dtb" on on
MK_STEP=P9
mkpack pack-step-P9 rec-marker "$w/marker.dtb" on on
MK_STEP=p0b
mkpack pack-step-lower rec-marker "$w/marker.dtb" on on
MK_STEP=
mkpack pack-nonce-lie rec-marker "$w/marker.dtb" on on
mset pack-nonce-lie panic_test_nonce fedcba9876543210
sha() { sha256sum "$1/recovery.img" | cut -c1-64; }

# -- trial configs the command line model refuses
cp "$tcfg" "$w/config-force"
echo CONFIG_CMDLINE_FORCE=y >> "$w/config-force"
cp "$tcfg" "$w/config-bootconfig"
echo CONFIG_BOOT_CONFIG=y >> "$w/config-bootconfig"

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
	if timeout -k 5 "$TMO" "$chk" $REFS "$@" > "$w/out" 2>&1; then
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
	if [ -n "$MUSTPASS" ]; then	# "|" separates several
		oldifs=$IFS
		IFS='|'
		for n in $MUSTPASS; do
			grep -E '^PASS' "$w/out" | grep -qF -- "$n" || { ok=0; miss="$miss [no PASS: $n]"; }
		done
		IFS=$oldifs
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
TPN() {	# trial pack args without --step: TPN <pack>
	echo "--pack $w/$1 --expect-recovery-sha256 $(sha "$w/$1")"
}
TP() {	# trial pack args with --step = the manifest's step (as the harness
	# passes the step it runs; R8: --step is required): TP <pack>
	echo "$(TPN "$1") $(python3 -I -c 'import json, sys
s = json.load(open(sys.argv[1])).get("step")
print("--step " + s if isinstance(s, str) and s.isalnum() else "")' "$w/$1/manifest.json")"
}
GOLD="DTB structurally identical to the base trial DTB"
SHIMOK="recovery.img loader is the shim bbea9590ba9b build"

# daily (S1, S3)
MUSTPASS="belongs to the checked Image|the Image's embedded config equals the validated base config|has no -dirty|with <hash> a prefix of --commit $rev"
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
case_ "daily build, bootargs twice (parser)" FAIL "S3 DTB: no property name twice in a node" \
	$D $WAIVE --mode daily --config "$dcfg" --image "$dimg" --dtb "$w/dupba.dtb"
case_ "daily config, trial Image (strings; vmlinux is the daily one)" FAIL \
	"Image: no 'trial panic reset:' string|belongs to the checked Image" $D $WAIVE \
	--mode daily --config "$dcfg" --image "$timg" --dtb "$w/daily.dtb"
case_ "daily Image + bare 'trial panic reset:'/'panic-test:'" FAIL \
	"Image: no 'trial panic reset:' string|Image: no 'panic-test:' string" $D $WAIVE \
	--mode daily --config "$dcfg" --image "$w/Image-bare" --dtb "$w/daily.dtb"
MUSTPASS="# CONFIG_CROWNLTE_TRIAL_PANIC_RESET is not set"
case_ "daily Image with the trial --config: mismatch, the embedded one is read" FAIL \
	"is byte-identical to the Image's embedded config (CONFIG_CROWNLTE_PANIC_TEST y, embedded absent" \
	$D $WAIVE --mode daily --config "$tcfg" --image "$dimg" --dtb "$w/daily.dtb"
MUSTPASS="the Image carries its build config"
case_ "daily build without --config (the embedded config only)" PASS - $D $WAIVE \
	--mode daily --image "$dimg" --dtb "$w/daily.dtb"
case_ "daily Image without the IKCFG block" FAIL \
	"the Image carries its build config (CONFIG_IKCONFIG=y): 0 IKCFG_ST|equals the Image's embedded config: not checked" \
	$D $WAIVE --mode daily --config "$dcfg" --image "$w/Image-noik" --dtb "$w/daily.dtb"
case_ "daily Image without the IKCFG block, no --config" FAIL \
	"the Image carries its build config (CONFIG_IKCONFIG=y): 0 IKCFG_ST" \
	$D $WAIVE --mode daily --image "$w/Image-noik" --dtb "$w/daily.dtb"
# S1 source scan and the --vmlinux binding
case_ "S1: whitespace-form registrations (git fixture, no --vmlinux)" FAIL \
	"drivers/fix/ws1.c:7 &ws1_nb: priority 255|drivers/fix/ws2.c:6 &ws2_nb: priority 300" \
	--src "$w/srcfix" --mode daily --config "$dcfg" --image "$dimg" --dtb "$w/daily.dtb"
case_ "S1: --vmlinux foreign to the Image" FAIL \
	"does not contain build-id" $SRC --vmlinux "$w/foreign/vmlinux" $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-on)
MUSTPASS="belongs to the checked Image"
case_ "S1: right vmlinux beside an older foreign archive, no waiver" FAIL \
	"&e9810_restart_nb: priority 2147483647 >= 255" \
	$SRC --vmlinux "$w/older/vmlinux" \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-on)
case_ "S1: --vmlinux is a FIFO (input type checked, no hang)" ERROR\(2\) - \
	$SRC --vmlinux "$w/pack-fifo/manifest.json" $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-on)
MUSTPASS="symbol table complete|trial Image is the series' pinned trial Image 2a69b4fd6edffa39|--step P0b equals the manifest step 'P0b'"
case_ "S1: --vmlinux of the trial build with the trial Image" PASS - $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-on)
MUSTPASS="belongs to the checked Image"
case_ "S1: trial vmlinux, anchor + cpuidle notifier stripped, no waiver" FAIL \
	"anchor s3c2410wdt_restart missing|&e9810_restart_nb: priority 2147483647 >= 255" \
	$SRC --vmlinux "$w/strip1/vmlinux" \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-on)
case_ "S1: trial vmlinux, local symbols discarded" FAIL \
	"no local symbols (stripped)" $SRC --vmlinux "$w/stripx/vmlinux" $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-on)
case_ "S1: trial vmlinux, no .symtab" FAIL \
	"no .symtab" $SRC --vmlinux "$w/stripall/vmlinux" $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-on)
# trial (S2)
MUSTPASS="carries the checked DTB exactly once"
case_ "trial build, marker+nonce DTB, pack on/nonce, ledger" PASS - $T $WAIVE $L \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-on)
MUSTPASS=$GOLD
case_ "trial build, marker DTB without nonce, pack on/off (every run has a nonce)" FAIL \
	"trial DTB has /chosen crownlte,panic-test-nonce|manifest panic_test 'off' = on" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker-nononce.dtb" $(TP pack-nononce)
# A10 variants (golden DTB gate)
MUSTPASS="manifest dtb_variant 's2i' is"
case_ "trial: s2i DTB (plan removed), dtb_variant s2i" PASS - $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/s2i.dtb" $(TP pack-s2i)
MUSTPASS=$GOLD
case_ "trial: s2i DTB, manifest dtb_variant no-sleep" FAIL "manifest dtb_variant 'no-sleep' is" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/s2i.dtb" $(TP pack-s2i-nsname)
MUSTPASS=$GOLD
case_ "trial: no-sleep DTB, manifest dtb_variant s2i" FAIL "manifest dtb_variant 's2i' is" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-marker-s2iname)
MUSTPASS=$SHIMOK
case_ "trial: the sleepu base as is (unattended plan) + marker + nonce" FAIL \
	"golden: /exynos9810-sleep: extra property samsung,trial-sleep-plan|$GOLD|manifest dtb_variant 's2i' is" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/plain.dtb" $(TP pack-plain)
MUSTPASS=$SHIMOK
case_ "trial: partial removal (deep-on-usb-host kept)" FAIL \
	"golden: /exynos9810-sleep: extra property samsung,trial-deep-on-usb-host|$GOLD|manifest dtb_variant 'no-sleep' is" \
	$T $WAIVE --mode trial --config "$tcfg" --image "$timg" --dtb "$w/partial.dtb" $(TP pack-partial)
# Image <-> source commit
MUSTPASS="has no -dirty"
case_ "SRC: --commit an older commit (Image from another build)" FAIL \
	"with <hash> a prefix of --commit $oldrev|manifest kernel_commit" $T $WAIVE --commit 80f45b2f3 \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-on)
MUSTPASS="has no -dirty"
case_ "SRC: Image banner hash changed" FAIL "with <hash> a prefix of --commit $rev" $T $WAIVE \
	--mode trial --image "$w/Image-banner" --dtb "$w/marker.dtb"
MUSTPASS="the Image's embedded config equals the validated base config"
case_ "SRC: Image release ends in -dirty" FAIL "has no -dirty|with <hash> a prefix of --commit" $T $WAIVE \
	--mode trial --image "$w/Image-dirty" --dtb "$w/marker.dtb"
MUSTPASS="with <hash> a prefix of --commit $rev"
case_ "SRC: manifest kernel_commit is another commit" FAIL "manifest kernel_commit '$oldrev'" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-kc)
# the golden config
MUSTPASS=$SHIMOK
case_ "CFG: embedded config with BLK_DEV_INITRD off" FAIL \
	"golden config: CONFIG_BLK_DEV_INITRD is not set, base =y|the Image's embedded config equals the validated base config" \
	$T $WAIVE --mode trial --image "$w/Image-initrd" --dtb "$w/marker.dtb" $(TP pack-cfginitrd)
RSYM=$(cat "$w/rand-sym")
MUSTPASS=$SHIMOK
case_ "CFG: embedded config with CONFIG_$RSYM off (random pick)" FAIL \
	"golden config: CONFIG_$RSYM is not set, base =y" \
	$T $WAIVE --mode trial --image "$w/Image-rand" --dtb "$w/marker.dtb" $(TP pack-cfgrand)
case_ "CFG: --base-config not the pinned one (the trial config)" FAIL \
	"is the validated r13/r15 embedded config|equals the validated base config: not compared" $T $WAIVE \
	--mode trial --image "$timg" --dtb "$w/marker.dtb" $(TP pack-on) --base-config "$tcfg"
MUSTPASS="with <hash> a prefix of --commit $rev"
case_ "CFG: daily Image checked as trial (allowlist values per mode)" FAIL \
	"golden config: CONFIG_CROWNLTE_TRIAL_PANIC_RESET is not set, the trial allowlist entry wants =y" $D $WAIVE \
	--mode trial --image "$dimg" --dtb "$w/marker.dtb" $(TP pack-on)
MUSTPASS="marker or nonce in the DTB => trial Image"
case_ "trial build, P0a shape (nonce, no marker), pack off/nonce" PASS - $T $WAIVE $L \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/nonce-only.dtb" $(TP pack-nonce)
case_ "P0a shape with the daily config and daily Image" FAIL \
	"marker or nonce in the DTB => trial config|marker or nonce in the DTB => trial Image" $D $WAIVE $L \
	--mode trial --config "$dcfg" --image "$dimg" --dtb "$w/nonce-only.dtb" $(TP pack-nonce)
case_ "P0a shape with the trial config and the daily Image" FAIL \
	"marker or nonce in the DTB => trial Image" $D $WAIVE $L \
	--mode trial --config "$tcfg" --image "$dimg" --dtb "$w/nonce-only.dtb" $(TP pack-nonce)
case_ "trial: nonce outside /chosen" FAIL "crownlte,panic-test-nonce only in /chosen|golden: /diagnostic-restart@14060000: extra property crownlte,panic-test-nonce" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/nonce-diag.dtb" $(TP pack-nonce-diag)
case_ "trial: ramoops@fed10000 disabled" FAIL "ramoops@fed10000 available|$GOLD" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/ramoops-off.dtb" $(TP pack-ramoops-off)
case_ "trial: ramoops@fed10000 without a compatible" FAIL "ramoops@fed10000 compatible \"ramoops\"|$GOLD" \
	$T $WAIVE --mode trial --config "$tcfg" --image "$timg" --dtb "$w/ramoops-nocompat.dtb" \
	$(TP pack-ramoops-nocompat)
MUSTPASS="ramoops@fed10000 compatible \"ramoops\" (RAMOOPS)"
case_ "trial: ramoops compatible \"RAMOOPS\" (strcasecmp; golden still differs)" FAIL \
	"compatible = 52414d4f4f505300, base 72616d6f6f707300" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/ramoops-case.dtb" $(TP pack-ramoops-case)
case_ "trial: a second available ramoops node first" FAIL "no other available node compatible|golden: extra node" \
	$T $WAIVE --mode trial --config "$tcfg" --image "$timg" --dtb "$w/ramoops-two.dtb" \
	$(TP pack-ramoops-two)
PRM="no ramoops.*, pstore.* or reserve_mem= parameter"
for c in "ramoops-param|ramoops.mem_size=0x8000" "ramoops-dash|ramoops.mem-size=0x8000" \
	"ramoops-quoted|ramoops.mem_address=0xfed10000)" \
	"ramoops-name|ramoops.mem_name=oops reserve_mem=32K:4096:oops" \
	"reserve-mem|(reserve-mem=32K:4096:oops)" "pstore-backend|(pstore.backend=ramoops)"; do
	f=${c%%|*} t=${c#*|}
	case_ "trial: bootargs $t" FAIL "$PRM|$t|$GOLD" \
		$T $WAIVE --mode trial --config "$tcfg" --image "$timg" --dtb "$w/$f.dtb" $(TP pack-$f)
done
case_ "trial: ramoops record-size 0x8000" FAIL "ramoops record-size = 00004000, as in the validated r13 trial DTB (00008000)|record-size = 00008000, base 00004000" \
	$T $WAIVE --mode trial --config "$tcfg" --image "$timg" --dtb "$w/ramoops-rec.dtb" $(TP pack-ramoops-rec)
case_ "trial: ramoops reg base 0xfed11000" FAIL "ramoops reg = 00000000fed1000000008000, as in the validated r13 trial DTB (00000000fed1100000008000)|$GOLD" \
	$T $WAIVE --mode trial --config "$tcfg" --image "$timg" --dtb "$w/ramoops-base.dtb" $(TP pack-ramoops-base)
case_ "trial: ramoops with a flags property" FAIL "ecc-size (flags)|extra property flags" \
	$T $WAIVE --mode trial --config "$tcfg" --image "$timg" --dtb "$w/ramoops-flags.dtb" $(TP pack-ramoops-flags)
# the golden diff: differences no specific check looks at
MUSTPASS=$SHIMOK
case_ "trial: /reserved-memory without ranges" FAIL "golden: /reserved-memory: missing property ranges|$GOLD" \
	$T $WAIVE --mode trial --config "$tcfg" --image "$timg" --dtb "$w/noranges.dtb" $(TP pack-noranges)
case_ "trial: a changed property in another node" FAIL \
	"golden: /reserved-memory/ect-table@a0000000: reg = 00000000a000000000033000, base 00000000a000000000032000|$GOLD" \
	$T $WAIVE --mode trial --config "$tcfg" --image "$timg" --dtb "$w/chgprop.dtb" $(TP pack-chgprop)
case_ "trial: an extra property in another node" FAIL \
	"golden: /reserved-memory/ect-table@a0000000: extra property foo,extra|$GOLD" \
	$T $WAIVE --mode trial --config "$tcfg" --image "$timg" --dtb "$w/extraprop.dtb" $(TP pack-extraprop)
case_ "trial: bootargs twice, the first without no_console_suspend" FAIL \
	"S2 DTB: no property name twice in a node|golden: duplicate property /chosen:bootargs|no_console_suspend before any" \
	$T $WAIVE --mode trial --config "$tcfg" --image "$timg" --dtb "$w/dupba.dtb" $(TP pack-dupba)
case_ "trial: no_console_suspend after \"--\"" FAIL "no_console_suspend before any \"--\"|$GOLD" \
	$T $WAIVE --mode trial --config "$tcfg" --image "$timg" --dtb "$w/dashdash.dtb" $(TP pack-dashdash)
# the config is the Image's own: an embedded CMDLINE_FORCE/BOOT_CONFIG
# fails whatever --config says; a --config that differs fails
MUSTPASS=$SHIMOK
case_ "trial: embedded config CMDLINE_FORCE=y, clean --config" FAIL \
	"config: CONFIG_CMDLINE_FORCE not =y|is byte-identical to the Image's embedded config (CONFIG_CMDLINE_FORCE absent, embedded y" \
	$T $WAIVE --mode trial --config "$tcfg" --image "$w/Image-force" --dtb "$w/marker.dtb" $(TP pack-cfgforce)
MUSTPASS=$SHIMOK
case_ "trial: embedded config CMDLINE_FORCE=y, no --config" FAIL "config: CONFIG_CMDLINE_FORCE not =y" \
	$T $WAIVE --mode trial --image "$w/Image-force" --dtb "$w/marker.dtb" $(TP pack-cfgforce)
MUSTPASS=$SHIMOK
case_ "trial: embedded config BOOT_CONFIG=y, no --config" FAIL "config: CONFIG_BOOT_CONFIG not =y" \
	$T $WAIVE --mode trial --image "$w/Image-bootconfig" --dtb "$w/marker.dtb" $(TP pack-cfgbootconfig)
MUSTPASS="config: CONFIG_CMDLINE_FORCE not =y"
case_ "trial: --config with CMDLINE_FORCE=y, the Image's own is clean" FAIL \
	"is byte-identical to the Image's embedded config (CONFIG_CMDLINE_FORCE y, embedded absent)" $T $WAIVE \
	--mode trial --config "$w/config-force" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-on)
MUSTPASS="config: CONFIG_BOOT_CONFIG not =y"
case_ "trial: --config with BOOT_CONFIG=y, the Image's own is clean" FAIL \
	"is byte-identical to the Image's embedded config (CONFIG_BOOT_CONFIG y, embedded is not set)" $T $WAIVE \
	--mode trial --config "$w/config-bootconfig" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-on)
case_ "trial build, nonce pack without --ledger-dir" FAIL "--ledger-dir not given" $T0 $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-on)
case_ "trial build, nonce already in the ledger" FAIL "nonce $NONCE not reserved yet" $T $WAIVE \
	--ledger-dir "$w/ledger-used" \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-on)
MUSTPASS="manifest panic_reset 'off' = marker off"
case_ "trial: disabled first diag node, marker on the enabled second" FAIL \
	"diagnostic-restart node is available|only on the guard's available|golden: extra node /diagnostic-restart-shadow@14060000" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/dupdis.dtb" $(TP pack-dupdis)
MUSTPASS="manifest panic_reset 'off' = marker off"
case_ "trial: two enabled diag nodes, marker on the second" FAIL \
	"only on the guard's available|golden: extra node /diagnostic-restart-first@14060000" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/dup2.dtb" $(TP pack-dup2)
case_ "trial: marker node reg with a second entry" FAIL "reg is exactly one entry|$GOLD" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/reg2.dtb" $(TP pack-reg2)
case_ "trial: marker with a value" FAIL "is an empty boolean property|samsung,trial-panic-reset not empty" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/markerval.dtb" $(TP pack-markerval)
MUSTPASS="manifest panic_reset 'off' = marker off"
case_ "trial: old node-form marker" FAIL "no node compatible samsung,trial-panic-reset|golden: extra node /trial-panic-reset@14060000" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/nodeform.dtb" $(TP pack-nodeform)
MUSTPASS=$SHIMOK
case_ "trial build, r13 sleepu DTB as is (plan, no marker, no nonce), pack off/off" FAIL \
	"$GOLD|trial DTB has /chosen crownlte,panic-test-nonce|manifest panic_test 'off' = on" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$dtb" $(TP pack-off)
case_ "trial build, r13 DTB, no --pack" FAIL "manifest checks: no --pack given" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$dtb"
case_ "trial build, r13 DTB, base DTB argument not the pinned one" FAIL "is the validated r13/r14/r15 DTB" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$dtb" $(TP pack-off) --base-dtb "$w/marker.dtb"
case_ "trial build, marker DTB, manifest says off" FAIL "manifest panic_reset" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $L $(TP pack-lie)
case_ "trial build, marker DTB, wrong expected recovery hash" FAIL \
	"expected hash for run-trial.sh" $T $WAIVE $L \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" \
	--pack "$w/pack-on" --expect-recovery-sha256 "$(printf '%064d' 0)"
case_ "daily config + daily Image as trial with marker DTB" FAIL \
	"=> CONFIG_CROWNLTE_TRIAL_PANIC_RESET=y|carries the checked Image exactly once|Image slot" $D $WAIVE $L \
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
	$T $WAIVE --mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" \
	--pack "$w/pack-fifo" --expect-recovery-sha256 "$(printf '%064d' 0)"
case_ "S4: reference r15 recovery.img is a FIFO (no hang)" FAIL \
	"reference r15 recovery.img --ref-recovery" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-on) \
	--ref-recovery "$w/pack-fifo/recovery.img"
case_ "S4: recovery.img loader without the Image and the DTB" FAIL \
	"carries the checked Image exactly once|carries the checked DTB exactly once|Image slot|DTB slot" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-noblob)
MUSTPASS="carries the checked Image exactly once"
case_ "S4: recovery.img loader with the Image but not the DTB" FAIL \
	"carries the checked DTB exactly once|DTB slot" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-nodtb)
case_ "S4: recovery.img is no Android boot image" FAIL \
	"is an Android boot image|carries the checked Image exactly once|$SHIMOK" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-raw)
case_ "S4: declared dt part past the end of the file (loader holds both blobs)" FAIL \
	"dt part (307200 bytes at" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-trunc)
case_ "S4: AOSP header_version 2 word at 40" FAIL "AOSP header_version 2" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-v2)
case_ "S4: data after SEANDROIDENFORCE" FAIL "is not all zero" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-tail)
case_ "S4: header id not the SHA-1 of the parts" FAIL "is not the SHA-1 of the parts" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-id)
case_ "S4: data in the kernel part's page padding" FAIL "kernel part: padding" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-pad)
case_ "S4: kernel load address zeroed" FAIL "header kernel_addr at 12 is 00000000" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-addr)
case_ "S4: one extra zero page" FAIL "file size 68151296, the packer writes exactly the partition length 68149248" \
	$T $WAIVE --mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-page)
case_ "S4: ramdisk part not the parent's (id matching)" FAIL "ramdisk part sha256" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-rd)
MUSTPASS="laid out as the packer writes it"
case_ "S4: manifest names another parent and length" FAIL \
	"manifest parent_recovery_sha256 is the validated parent|manifest recovery_bytes is the partition length" \
	$T $WAIVE --mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-mlie)
# S4: the shim build
MUSTPASS=$SHIMOK
case_ "S4: manifest shim_commit fa18bcf4 (the packer's default)" FAIL "manifest shim_commit is bbea9590ba9b" \
	$T $WAIVE --mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-oldcommit)
MUSTPASS=$SHIMOK
case_ "S4: manifest ramdisk_sha256 not the loader's ramdisk" FAIL "manifest ramdisk_sha256" \
	$T $WAIVE --mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-rdlie)
MUSTPASS=$SHIMOK
case_ "S4: packer's default ramdisk, manifest hash matching it" FAIL \
	"the loader's ramdisk slot is the validated trial ramdisk 2ff23fe1a0b7983e (292511 bytes, sha256 7703405b|manifest ramdisk_sha256 is the validated trial ramdisk 2ff23fe1a0b7983e ('7703405b" \
	$T $WAIVE --mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-oldrd)
MUSTPASS="manifest shim_commit is bbea9590ba9b"
case_ "S4: loader built from shim fa18bcf4, manifest says bbea9590" FAIL \
	"loader not the r15 shim build: |$SHIMOK" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-oldshim)
case_ "S4: loader with a call NOPed" FAIL "loader not the r15 shim build: text byte|$SHIMOK" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-nop)
case_ "S4: loader with a changed string" FAIL "loader not the r15 shim build: data byte|$SHIMOK" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-str)
case_ "S4: loader with an ADRP pair aimed 8 bytes off" FAIL "loader not the r15 shim build: ADRP pair at|$SHIMOK" \
	$T $WAIVE --mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-adrp)
case_ "S4: loader with an unrelocated data pointer" FAIL "loader not the r15 shim build: u64 at|$SHIMOK" \
	$T $WAIVE --mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-ptr)
MUSTPASS="laid out as the packer writes it"
case_ "S4: packer build output, --allow-build-dirs" PASS - $T $WAIVE --allow-build-dirs \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-build)
case_ "S4: packer build output without --allow-build-dirs" FAIL "extra: loader-build.log" $T $WAIVE \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-build)
case_ "S4: bad build output (dir log, outside link, .tar)" FAIL \
	"loader-build.log is a regular file (directory)|points outside it|no .tar" $T $WAIVE --allow-build-dirs \
	--mode trial --config "$tcfg" --image "$timg" --dtb "$w/marker.dtb" $(TP pack-build-bad)
# A10.2 step binding (impl review R7): each step's own shape passes, with
# --step the same step
for s in P0a P0x P8; do
	MUSTPASS="step $s (manifest) needs the no-sleep DTB variant: the DTB is no-sleep|step $s needs the marker off: the DTB's marker is off|--step $s equals the manifest step '$s'"
	case_ "step $s: no-sleep, marker off pack, --step $s" PASS - $T $WAIVE --step $s \
		--mode trial --image "$timg" --dtb "$w/nonce-only.dtb" $(TPN pack-step-$s)
done
for s in P0b N1 N2 P1; do
	MUSTPASS="step $s (manifest) needs the no-sleep DTB variant: the DTB is no-sleep|step $s needs the marker on: the DTB's marker is on|--step $s equals the manifest step '$s'"
	case_ "step $s: no-sleep, marker on pack, --step $s" PASS - $T $WAIVE --step $s \
		--mode trial --image "$timg" --dtb "$w/marker.dtb" $(TPN pack-step-$s)
done
MUSTPASS="step P4 (manifest) needs the s2i DTB variant: the DTB is s2i|step P4 needs the marker on: the DTB's marker is on|--step P4 equals the manifest step 'P4'"
case_ "step P4: s2i, marker on pack, --step P4" PASS - $T $WAIVE --step P4 \
	--mode trial --image "$timg" --dtb "$w/s2i.dtb" $(TPN pack-step-P4)
# a valid pack used for another step
MUSTPASS="step P0b needs the marker on: the DTB's marker is on|$GOLD"
case_ "step: P0b pack checked as P0a (--step P0a)" FAIL "--step P0a equals the manifest step 'P0b'" $T $WAIVE \
	--step P0a --mode trial --image "$timg" --dtb "$w/marker.dtb" $(TPN pack-step-P0b)
MUSTPASS="step P0a (manifest) needs the no-sleep DTB variant|$GOLD"
case_ "step: P0b-shaped pack (marker on) whose manifest says P0a" FAIL \
	"step P0a needs the marker off: the DTB's marker is on|step P0a needs manifest panic_reset off ('on')" \
	$T $WAIVE --step P0a --mode trial --image "$timg" --dtb "$w/marker.dtb" $(TPN pack-step-P0a-onpack)
MUSTPASS="step P0a needs manifest panic_reset off ('off')"
case_ "step: marker-on DTB, manifest P0a and panic_reset off" FAIL \
	"step P0a needs the marker off: the DTB's marker is on|manifest panic_reset 'off' = marker on" \
	$T $WAIVE --mode trial --image "$timg" --dtb "$w/marker.dtb" $(TPN pack-step-P0a-offname)
case_ "step: no-sleep pack checked as P4 (--step P4)" FAIL "--step P4 equals the manifest step 'P0b'" $T $WAIVE \
	--step P4 --mode trial --image "$timg" --dtb "$w/marker.dtb" $(TPN pack-step-P0b)
MUSTPASS="step P4 needs the marker on: the DTB's marker is on"
case_ "step: no-sleep pack whose manifest says P4" FAIL \
	"step P4 (manifest) needs the s2i DTB variant: the DTB is no-sleep|step P4 needs manifest dtb_variant s2i ('no-sleep')" \
	$T $WAIVE --step P4 --mode trial --image "$timg" --dtb "$w/marker.dtb" $(TPN pack-step-P4-nosleep)
MUSTPASS="step P4 needs manifest dtb_variant s2i ('s2i')"
case_ "step: no-sleep pack, manifest P4 and dtb_variant s2i" FAIL \
	"step P4 (manifest) needs the s2i DTB variant: the DTB is no-sleep|manifest dtb_variant 's2i' is" \
	$T $WAIVE --mode trial --image "$timg" --dtb "$w/marker.dtb" $(TPN pack-step-P4-s2iname)
case_ "step: s2i pack whose manifest says P0b" FAIL \
	"step P0b (manifest) needs the no-sleep DTB variant: the DTB is s2i|manifest dtb_variant 'no-sleep' is" \
	$T $WAIVE --mode trial --image "$timg" --dtb "$w/s2i.dtb" $(TPN pack-step-P0b-s2i)
case_ "step: manifest without step" FAIL \
	"manifest step None is an A10.2 step|pack shape bound to an A10.2 step: no step" $T $WAIVE \
	--mode trial --image "$timg" --dtb "$w/marker.dtb" $(TPN pack-step-none)
MUSTPASS="step P0b (--step) needs the no-sleep DTB variant: the DTB is no-sleep"
case_ "step: manifest without step, --step P0b" FAIL \
	"manifest step None is an A10.2 step|--step P0b equals the manifest step None" $T $WAIVE \
	--step P0b --mode trial --image "$timg" --dtb "$w/marker.dtb" $(TPN pack-step-none)
case_ "step: manifest step P9 (unknown)" FAIL \
	"manifest step 'P9' is an A10.2 step|pack shape bound to an A10.2 step: no step" $T $WAIVE \
	--mode trial --image "$timg" --dtb "$w/marker.dtb" $(TPN pack-step-P9)
case_ "step: manifest step p0b (case matters)" FAIL "manifest step 'p0b' is an A10.2 step" $T $WAIVE \
	--mode trial --image "$timg" --dtb "$w/marker.dtb" $(TPN pack-step-lower)
case_ "step: --step P9 (unknown) on a P0b pack" FAIL \
	"--step 'P9' is an A10.2 step|--step P9 equals the manifest step 'P0b'" $T $WAIVE \
	--step P9 --mode trial --image "$timg" --dtb "$w/marker.dtb" $(TPN pack-step-P0b)
case_ "step: --step without --pack" FAIL "no --pack: no manifest step to bind|manifest checks: no --pack given" \
	$T $WAIVE --step P0b --mode trial --image "$timg" --dtb "$w/marker.dtb"
case_ "step: --step on a daily check" FAIL "a daily image is built for no A10.2 step" $D $WAIVE \
	--step P0a --mode daily --image "$dimg" --dtb "$w/daily.dtb"
case_ "manifest panic_test_nonce is not the DTB's nonce" FAIL \
	"manifest panic_test_nonce 'fedcba9876543210' is the DTB's nonce ($NONCE)" $T $WAIVE \
	--mode trial --image "$timg" --dtb "$w/marker.dtb" $(TP pack-nonce-lie)
# R8: --step is required for a trial pack (a valid P0b pack without it)
MUSTPASS="$GOLD|step P0b (manifest) needs the no-sleep DTB variant: the DTB is no-sleep|step P0b needs the marker on: the DTB's marker is on|$SHIMOK"
case_ "step: valid P0b pack checked without --step" FAIL \
	"--step given (required for a trial pack: the step the harness is about to run; manifest step 'P0b')" \
	$T $WAIVE --mode trial --image "$timg" --dtb "$w/marker.dtb" $(TPN pack-step-P0b)
# R8, A10: one trial Image for the series; another trial build of the same
# commit and config (same banner and embedded config, other bytes) fails
MUSTPASS="the Image's embedded config equals the validated base config|has no -dirty|with <hash> a prefix of --commit $rev"
case_ "SRC: another same-config trial build (Image hash not the pinned one)" FAIL \
	"trial Image is the series' pinned trial Image 2a69b4fd6edffa39 (sha256 " $T $WAIVE \
	--mode trial --image "$w/Image-other" --dtb "$w/marker.dtb" $(TP pack-on)

# pack-panic.py reads STEPS and VARIANTS from the checker beside it and
# refuses if its own copies differ; it refuses environment overrides of
# the old packer's inputs. run_ <name> <want 0|nonzero> <output text> cmd...
run_() {
	name=$1 want=$2 needle=$3 && shift 3
	if timeout -k 5 60 "$@" > "$w/out" 2>&1; then rc=0; else rc=$?; fi
	if { [ "$want" = 0 ] && [ $rc -eq 0 ]; } || { [ "$want" = nonzero ] && [ $rc -ne 0 ] && [ $rc -ne 124 ]; }; then
		if grep -qF -- "$needle" "$w/out"; then
			pass=$((pass + 1))
			printf 'ok   %-66s rc %d\n' "$name" $rc
			return
		fi
	fi
	fail=$((fail + 1))
	printf 'BAD  %-66s rc %d, want %s with "%s"\n' "$name" $rc "$want" "$needle"
	sed 's/^/     /' "$w/out" | head -n 8
}
PP=$here/pack-panic.py
run_ "pack-panic.py: its tables agree with the checker's" 0 "STEPS, VARIANTS and the pinned hashes agree with" \
	python3 -I "$PP" --check-tables
mkdir "$w/pp1" "$w/pp2" "$w/pp3"
cp "$PP" "$w/pp1/pack-panic.py"
cp "$PP" "$w/pp2/pack-panic.py"
cp "$PP" "$w/pp3/pack-panic.py"
sed 's/^    "P4": ("s2i", "on"),$/    "P4": ("no-sleep", "on"),/' "$chk" > "$w/pp1/check-panic-pack.sh"
sed 's/^    "s2i": (("\/exynos9810-sleep", "samsung,trial-sleep-plan"),),$/    "s2i": (),/' "$chk" > "$w/pp2/check-panic-pack.sh"
sed 's/^TRIAL_IMAGE_SHA256 = "2a69b4fd/TRIAL_IMAGE_SHA256 = "3a69b4fd/' "$chk" > "$w/pp3/check-panic-pack.sh"
if cmp -s "$chk" "$w/pp1/check-panic-pack.sh" || cmp -s "$chk" "$w/pp2/check-panic-pack.sh" ||
   cmp -s "$chk" "$w/pp3/check-panic-pack.sh"; then
	fail=$((fail + 1)); echo "BAD  pack-panic.py table mutants: sed did not change the checker copy"
fi
run_ "pack-panic.py: checker STEPS P4 = no-sleep (mutant) refused" nonzero "STEPS differ" \
	python3 -I "$w/pp1/pack-panic.py" --check-tables
run_ "pack-panic.py: checker VARIANTS s2i empty (mutant) refused" nonzero "VARIANTS differ" \
	python3 -I "$w/pp2/pack-panic.py" --check-tables
run_ "pack-panic.py: checker TRIAL_IMAGE_SHA256 other (mutant) refused" nonzero "TRIAL_IMAGE_SHA256 differ" \
	python3 -I "$w/pp3/pack-panic.py" --check-tables
for e in KO SHIM DTB_NAME RAMDISK RAMDISK_SHA256 PURPOSE KERNEL_SOURCE; do
	run_ "pack-panic.py: environment $e= refused" nonzero "environment override $e" \
		env "$e=" python3 -I "$PP" --check-tables
done
run_ "pack-panic.py: unknown step P9 refused" nonzero "invalid choice: 'P9'" \
	python3 -I "$PP" P9 x --build /nonexistent --commit 0000000000000000000000000000000000000000 \
	--src /nonexistent --ledger-dir /nonexistent

# -- pack-panic.py end to end (R8). Copies of pack-panic.py whose OUT_ROOT
#    is $w/ppout (nothing else changed) run beside a checker copy: the
#    checker as is (ppok), one that always exits 1 after its checks
#    (ppfail), one that records its pid and sleeps (ppterm: the generator
#    gets SIGTERM while it runs). Build dir: copies of the trial Image and
#    vmlinux. After each failure there is no final dir, no staging dir, no
#    private /tmp dir, no shim worktree (and no checker process); then a
#    rerun with the same name publishes the pack, and one more run with
#    that name is refused. Another trial Image is refused before building.
ppname=selftest-pp-$$
mkdir -p "$w/ppout" "$w/ppbuild/arch/arm64/boot" "$w/ppother/arch/arm64/boot"
cp "$timg" "$w/ppbuild/arch/arm64/boot/Image"
cp "$tobj/vmlinux" "$w/ppbuild/vmlinux"
cp "$w/Image-other" "$w/ppother/arch/arm64/boot/Image"
: > "$w/ppother/vmlinux"
python3 -I - "$PP" "$chk" "$w" <<'PY'
import ast, os, re, sys
pp, chk, w = sys.argv[1:]
P, C = open(pp).read(), open(chk).read()
old = "OUT_ROOT = K / 'rom-ram'\n"
assert P.count(old) == 1
P = P.replace(old, "OUT_ROOT = Path(%r)\n" % (w + "/ppout"))
# the shim repository the generator adds its worktree to
r = re.search(r"^R = Path\('([^']+)'\)$", P, re.M).group(1)
s = re.search(r"^SHIM_REPO = R / '([^']+)'$", P, re.M).group(1)
open(w + "/ppshimrepo", "w").write(r + "/" + s)
fin, start = "sys.exit(1 if nf else 0)\n", "a = ap.parse_args(sys.argv[1:])\n"
assert C.count(fin) == 1 and C.count(start) == 1
pid = w + "/checker-pid"
muts = {"ppok": C, "ppfail": C.replace(fin, "sys.exit(1)\n"),
        "ppterm": C.replace(start, start + "open(%r, 'w').write(str(os.getpid())); os.rename(%r, %r)\n"
                            "__import__('time').sleep(900)\n" % (pid + ".tmp", pid + ".tmp", pid))}
# ppcoll: the failing checker, and every mkdtemp candidate sequence starts
# with COLLIDE (each use counted in coll-hits)
imp = "import argparse, ast, ctypes, hashlib, json, os, re, shutil, signal, stat, struct, subprocess, sys, tempfile, zlib\n"
assert P.count(imp) == 1
PC = P.replace(imp, imp + "_cands = tempfile._get_candidate_names\n"
               "def _collide():\n"
               "    open(%r, 'a').write('x')\n"
               "    yield 'COLLIDE'\n"
               "    yield from _cands()\n"
               "tempfile._get_candidate_names = _collide\n" % (w + "/coll-hits"))
for d, c in list(muts.items()) + [("ppcoll", muts["ppfail"])]:
    os.mkdir(w + "/" + d)
    open(w + "/" + d + "/pack-panic.py", "w").write(PC if d == "ppcoll" else P)
    open(w + "/" + d + "/check-panic-pack.sh", "w").write(c)
    os.chmod(w + "/" + d + "/check-panic-pack.sh", 0o755)
PY
ppshim=$(cat "$w/ppshimrepo")
git -C "$ppshim" worktree list --porcelain > "$w/wt-before"
PPARGS="P0b $ppname --build $w/ppbuild --commit $rev --src $tree --ledger-dir $w/ledger $WAIVE"
ppleft() {	# ppleft [final]: what a run left behind (empty: nothing)
	[ "${1:-}" = final ] || [ ! -e "$w/ppout/$ppname" ] || printf 'final dir %s; ' "$w/ppout/$ppname"
	for x in "$w/ppout"/.pack-panic-staging.* /tmp/pack-panic-"$ppname".*; do
		[ ! -e "$x" ] || printf '%s; ' "$x"
	done
	git -C "$ppshim" worktree list --porcelain | grep -F "/pack-panic-$ppname." | tr '\n' ' ' || :
}
ppverdict() {	# ppverdict <name> <rc> <want rc> <output text> <what is wrong>
	if [ "$2" -eq "$3" ] && grep -qF -- "$4" "$w/out" && [ -z "$5" ]; then
		pass=$((pass + 1))
		printf 'ok   %-66s rc %d\n' "$1" "$2"
	else
		fail=$((fail + 1))
		printf 'BAD  %-66s rc %d, want %d with "%s"%s\n' "$1" "$2" "$3" "$4" "${5:+ (wrong: $5)}"
		sed 's/^/     /' "$w/out" | tail -n 12
	fi
}
# the daily BOOT pin (full sha256): a copy whose DAILY_BOOT is another
# regular file (and OUT_ROOT a private dir) is refused, naming the pinned digest;
# the daily BOOT is hashed before the Image pin, so another Image does not matter
mkdir "$w/pp4"
printf 'not the daily BOOT\n' > "$w/pp4/BOOT.img"
sed -e "s|^DAILY_BOOT = K / 'backups-20261125-boot-magisk31/BOOT.img'\$|DAILY_BOOT = Path('$w/pp4/BOOT.img')|" \
	-e "s|^OUT_ROOT = K / 'rom-ram'\$|OUT_ROOT = Path('$w/pp4')|" "$PP" > "$w/pp4/pack-panic.py"
[ "$(grep -c "^DAILY_BOOT = Path('$w/pp4/BOOT.img')\$\|^OUT_ROOT = Path('$w/pp4')\$" "$w/pp4/pack-panic.py")" = 2 ] ||
	{ fail=$((fail + 1)); echo "BAD  pack-panic.py DAILY_BOOT copy: DAILY_BOOT and OUT_ROOT not both replaced"; }
cp "$chk" "$w/pp4/check-panic-pack.sh"
run_ "pack-panic.py: another daily BOOT backup refused" nonzero \
	"not the pinned 4588811e3de251a99e4aa93f25a771926b2f0b339c1ecbe2e6a48fcd17b5c0b4" \
	python3 -I "$w/pp4/pack-panic.py" P0b "selftest-pp4-$$" --build "$w/ppother" --commit "$rev" --src "$tree" \
	--ledger-dir "$w/ledger"
run_ "pack-panic.py: another trial Image refused before building" nonzero \
	"is the series' pinned trial Image 2a69b4fd6edffa39 (sha256 " \
	python3 -I "$w/ppok/pack-panic.py" P0b "$ppname" --build "$w/ppother" --commit "$rev" --src "$tree" \
	--ledger-dir "$w/ledger"
[ -z "$(ppleft)" ] || { fail=$((fail + 1)); echo "BAD  pack-panic.py: the refused Image left: $(ppleft)"; }
if timeout -k 5 1500 python3 -I "$w/ppfail/pack-panic.py" $PPARGS > "$w/out" 2>&1; then rc=0; else rc=$?; fi
ppverdict "pack-panic.py: checker fails: no final dir, staging or worktree" $rc 1 \
	"check-panic-pack.sh on the pack (exit 1)" "$(ppleft)"
rm -f "$w/checker-pid"
python3 -I "$w/ppterm/pack-panic.py" $PPARGS > "$w/out" 2>&1 &
gp=$!
i=0
while [ ! -s "$w/checker-pid" ] && kill -0 "$gp" 2> /dev/null && [ $i -lt 1500 ]; do
	sleep 1
	i=$((i + 1))
done
cpid=$(cat "$w/checker-pid" 2> /dev/null || echo none)
kill -TERM "$gp" 2> /dev/null || :
rc=0
wait "$gp" || rc=$?
left=$(ppleft)
if [ "$cpid" = none ]; then
	left="${left}the checker never ran; "
elif kill -0 "$cpid" 2> /dev/null; then
	left="${left}checker $cpid still running; "
	kill -KILL "$cpid" 2> /dev/null || :
fi
ppverdict "pack-panic.py: SIGTERM during the checker: no final dir, staging or worktree" $rc 143 \
	"interrupted by signal 15; nothing was published" "$left"
if timeout -k 5 1500 python3 -I "$w/ppok/pack-panic.py" $PPARGS > "$w/out" 2>&1; then rc=0; else rc=$?; fi
left=$(ppleft final)
[ "$(ls -A "$w/ppout/$ppname" 2> /dev/null | tr '\n' ' ')" = "manifest.json recovery.img " ] ||
	left="${left}final dir holds: $(ls -A "$w/ppout/$ppname" 2> /dev/null | tr '\n' ' '); "
[ "$(stat -c %a "$w/ppout/$ppname" 2> /dev/null)" = "$(printf '%o' $((0777 & ~$(umask))))" ] ||
	left="${left}final dir mode $(stat -c %a "$w/ppout/$ppname" 2> /dev/null); "
# the manifest carries the pinned daily BOOT digest (the new backup's full sha256)
python3 -I -c 'import json, sys; sys.exit(json.load(open(sys.argv[1]))["daily_boot_sha256"] != sys.argv[2])' \
	"$w/ppout/$ppname/manifest.json" 4588811e3de251a99e4aa93f25a771926b2f0b339c1ecbe2e6a48fcd17b5c0b4 2> /dev/null ||
	left="${left}manifest daily_boot_sha256 is not 4588811e...c0b4; "
ppverdict "pack-panic.py: rerun with the same name publishes the pack" $rc 0 \
	"pack $w/ppout/$ppname: step P0b, no-sleep, marker on, recovery_sha256 " "$left"
run_ "pack-panic.py: the final name exists: refused" nonzero "FAIL: work dir exists" \
	python3 -I "$w/ppok/pack-panic.py" $PPARGS
# R9-2: directories under the first candidate name exist already; the
# failing run must make its own under other names and touch neither
ppc=selftest-ppc-$$
ctmp=/tmp/pack-panic-$ppc.COLLIDE cstg=$w/ppout/.pack-panic-staging.$ppc.COLLIDE
mkdir "$ctmp"		# made here (mkdir fails if it exists), then removed on exit
trap 'rm -rf -- "$w" "$ctmp"' EXIT
mkdir "$cstg"
echo keep > "$ctmp/keep"
echo keep > "$cstg/recovery.img"
echo keep > "$cstg/manifest.json"
: > "$w/coll-hits"
if timeout -k 5 1500 python3 -I "$w/ppcoll/pack-panic.py" P0b "$ppc" --build "$w/ppbuild" --commit "$rev" \
	--src "$tree" --ledger-dir "$w/ledger" $WAIVE > "$w/out" 2>&1; then rc=0; else rc=$?; fi
left=
[ "$(cat "$w/coll-hits")" = xx ] || left="${left}COLLIDE offered $(wc -c < "$w/coll-hits") times, want 2; "
[ "$(ls -A "$ctmp" 2> /dev/null | tr '\n' ' ')" = "keep " ] && [ "$(cat "$ctmp/keep")" = keep ] ||
	left="${left}$ctmp changed: $(ls -A "$ctmp" 2> /dev/null | tr '\n' ' '); "
[ "$(ls -A "$cstg" 2> /dev/null | tr '\n' ' ')" = "manifest.json recovery.img " ] && [ "$(cat "$cstg/recovery.img")" = keep ] &&
	[ "$(cat "$cstg/manifest.json")" = keep ] || left="${left}$cstg changed: $(ls -A "$cstg" 2> /dev/null | tr '\n' ' '); "
for x in "$w/ppout"/.pack-panic-staging."$ppc".* /tmp/pack-panic-"$ppc".* "$w/ppout/$ppc"; do
	[ "$x" = "$ctmp" ] || [ "$x" = "$cstg" ] || [ ! -e "$x" ] || left="${left}$x; "
done
ppverdict "pack-panic.py: existing dirs under its candidate names untouched" $rc 1 \
	"check-panic-pack.sh on the pack (exit 1)" "$left"
trap 'rm -rf -- "$w"' EXIT	# drop $ctmp from the trap first: it is deleted once, here
rm -rf -- "$ctmp"
git -C "$ppshim" worktree list --porcelain > "$w/wt-after"
if cmp -s "$w/wt-before" "$w/wt-after"; then
	pass=$((pass + 1))
	printf 'ok   %-66s\n' "pack-panic.py: the shim repository's worktree list is unchanged"
else
	fail=$((fail + 1))
	printf 'BAD  %-66s\n' "pack-panic.py: the shim repository's worktree list changed"
	diff "$w/wt-before" "$w/wt-after" | head -n 8 | sed 's/^/     /'
fi
echo "selftest: $pass ok, $fail bad"
[ "$fail" -eq 0 ]
