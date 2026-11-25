#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# check-panic-pack.sh: packaging assertions of the crownlte panic-restart
# series (design r8, A6 S1-S3 and the pack-output/manifest part of S4).
# Read-only; fails the pack build on any failed assertion.
#
#   check-panic-pack.sh --mode trial|daily --image Image [--config .config]
#       --dtb file.dtb --src <kernel git tree> [--commit REV]
#       [--vmlinux <build>/vmlinux] [--waive PATH:NOTIFIER]...
#       [--ledger-dir DIR] [--base-dtb r13.dtb] [--ref-recovery r15/recovery.img]
#       [--base-config r13/config]
#       [--pack DIR --expect-recovery-sha256 HEX [--allow-build-dirs]]
#       [--step P0a|P0x|P0b|P8|N1|N2|P1|P4] (trial: required; daily: refused)
#
# Three references are pinned by sha256 here, read from the paths given
# (defaults: their gekko locations): the validated base trial DTB
# (int16-tools/ko-sleepu-r13/.../exynos9810-crownlte-romram-v23a-int16-
# sleepu.dtb, 09d59e45..., r13/r14/r15), the validated r15 recovery.img
# (pack-romram-int16-sleepu-r15, 4d2ec529..., shim bbea9590) and the
# validated base config (31502178..., see GOLDEN CONFIG). A fourth, the
# trial ramdisk (build-60 diagnostic-initramfs.cpio.gz, 2ff23fe1...,
# r13/r14/r15), is pinned by hash only. If a later pack legitimately needs
# another DT change, config, shim or ramdisk, BASE_DTB_SHA256,
# BASE_CONFIG_SHA256/CFG_ALLOW, SHIM_COMMIT/REF_* or RAMDISK_SHA256 are
# updated deliberately, in their own commit that says why; the checker
# never accepts a second base.
#
# Golden gates (design r8 A6, lead ruling 2026-11-25, impl reviews R4, R6):
# - DTB: a trial DTB is the base DTB with exactly one A10 variant applied,
#   no-sleep (samsung,trial-suspend-on-charger on .../battery-monitor@36,
#   samsung,trial-deep-on-usb-host and samsung,trial-sleep-plan on
#   /exynos9810-sleep removed) or s2i (only samsung,trial-sleep-plan
#   removed), plus the nonce (always: every A10.2 run has one, so manifest
#   panic_test is "on") and the marker iff manifest panic_reset is "on".
#   Manifest dtb_variant (no-sleep|s2i) names the variant the DTB is. The
#   unmodified base (the unattended sleep plan) and a partial removal fail.
# - Config: the Image's embedded config equals the base config in every
#   CONFIG_ line (set, =m, "is not set", value, absent) but the symbols of
#   CFG_ALLOW, each of which must have the value given there for the mode.
# - Image <-> source: the Image's "Linux version <release> (" banners name
#   one release ending in -g<hash> (CONFIG_LOCALVERSION_AUTO=y), no -dirty,
#   and <hash> is a prefix of --commit resolved in --src; manifest
#   kernel_commit is that full commit. Packs built before this rule (r13-
#   r15: "-crownlte-diag+") fail it.
# - Step (impl review R7): a trial pack is built for one A10.2 run. Its
#   manifest step must be one of STEPS, and STEPS (the A10.2 Pack column)
#   gives the shape that step needs: P0a, P0x, P8 = no-sleep with the
#   marker off; P0b, N1, N2, P1 = no-sleep with the marker on; P4 = s2i
#   with the marker on. The DTB's variant and marker and the manifest's
#   dtb_variant and panic_reset must all equal it, so a valid pack of
#   another step fails (a P0b pack used for P0a, a no-sleep pack for P4).
#   --step S (the step the harness is about to run) is required in trial
#   mode and must equal the manifest step (impl review R8: a pack checked
#   without it was validated only against its own manifest); daily mode
#   refuses it. pack-panic.py beside this script reads STEPS, VARIANTS and
#   the pinned hashes from here and refuses to run if its own copies differ.
# - Trial Image (A10: one trial Image for the whole series): in trial mode
#   the checked Image's sha256 must be TRIAL_IMAGE_SHA256, the f5c107e52
#   trial build (2a69b4fd...). Another build of the same source and config
#   fails, so no step of the series runs on a different Image. A deliberate
#   new trial build updates TRIAL_IMAGE_SHA256 in its own commit, and every
#   step already run on the old Image is then re-run on the new one.
#
# The kernel config is the one the checked Image carries (CONFIG_IKCONFIG=y:
# kernel/configs.c puts the build's .config, gzipped, between "IKCFG_ST" and
# "IKCFG_ED" in .rodata, as scripts/extract-ikconfig reads it): exactly one
# such block, one gzip member ending right at "IKCFG_ED". Every config-
# derived check (S1 options and anchors, S2 options, CMDLINE_FORCE/EXTEND,
# BOOT_CONFIG, CMDLINE, S3) reads that config, never a file the operator
# names: a config file proves nothing about the Image. --config is optional;
# if given it must be byte-identical to the embedded config, else FAIL. An
# Image without the block (IKCONFIG off or =m) FAILs: its config cannot be
# established. With --pack the Image is the one in recovery.img: S4 requires
# the loader's Image slot to hold exactly the checked Image's bytes.
#
# DTBs are parsed as the kernel unflattens them; a property name twice in
# one node fails (the kernel reads the first; so does this check).
#
# Inputs (--image, --config, --dtb, --vmlinux) must be regular files; the
# pack's entries are checked by type (lstat) before anything in the pack is
# opened, so a FIFO or device there fails instead of blocking.
#
# The diagnostic-restart node is selected as the kernel selects it: the
# first node in DT order whose compatible holds
# "samsung,exynos9810-crownlte-diagnostic-restart" (case-insensitive), then
# of_device_is_available() on that node only. The trial marker is the
# boolean property samsung,trial-panic-reset on that node (A3.2 item 1);
# its reg must be exactly one entry that translates to 0x14060000/0x4000.
#
# S1 (both modes): config has no modules, no syscon reboot/reboot-mode, no
#    kexec/crash dump, EFI, KGDB or pseudo-NMI, PM_AUTOSLEEP not set; the
#    Image has no "syscon-reboot" string; no restart handler at priority
#    >= 255 other than the diagnostic guard in the sources at REV (files are
#    selected by identifier, calls and .priority parsed with any legal
#    whitespace). With --vmlinux, and only when that vmlinux's GNU build-id
#    note is inside the Image and its symbol table is shown complete (a
#    .symtab with local symbols, holding every anchor: the guard's
#    notifier_block and callback, the watchdog core's restart notifier and
#    the s3c2410 watchdog's .restart op, each built in by the config), a
#    registration counts as not linked when the symbol it registers (the
#    &notifier_block, its notifier_call for a member notifier, or the
#    handler callback) is absent from that vmlinux's symbol table; a
#    registration whose symbol cannot be named counts as linked. Otherwise
#    S1 FAILs and every registration counts as linked. (A symbol stripped
#    by name that is no anchor cannot be detected: the vmlinux is trusted
#    as the build wrote it, the anchors catch the usual strip modes.)
#    The DT-only mmc-pwrseq-emmc handler counts only if the DTB has an
#    available node for it; --waive accepts a reviewed handler and prints it.
#    The DTB's /psci compatible is printed and must equal the manifest's.
# S2 (trial): the gate is a golden diff: the DTB is structurally identical
#    to the base trial DTB with one A10 variant's removals applied (header
#    version/boot cpu, /memreserve/, every node by path and order, every
#    property by name, value bytes and order, no duplicate) except exactly
#    the empty samsung,trial-panic-reset on the base's selected
#    diagnostic-restart node and a 16-hex /chosen crownlte,panic-test-nonce;
#    every other difference fails and is printed (against the manifest's
#    dtb_variant, else the closer variant). The nonce is required. The
#    specific checks below stay as explanation lines.
#    Command line: early_init_dt_scan_chosen() is modelled (the first
#    bootargs, cut to COMMAND_LINE_SIZE, CONFIG_CMDLINE only when bootargs
#    is empty); CONFIG_CMDLINE_FORCE, CONFIG_CMDLINE_EXTEND or
#    CONFIG_BOOT_CONFIG =y fail (not modelled); parameters after "--" are
#    init's, not the kernel's (parse_args()), so no_console_suspend must
#    come before it.
#    Any samsung,trial-panic-reset property => CONFIG_CROWNLTE_
#    TRIAL_PANIC_RESET=y; the property only on the selected, available
#    diagnostic node, empty, never as a node compatible; reg as above when
#    set; crownlte,panic-test-nonce only in /chosen; a nonce =>
#    CONFIG_CROWNLTE_PANIC_TEST=y, 16 lowercase hex, not reserved yet:
#    --ledger-dir (a copy of the PC ledger panic-test-ledger, one file per
#    reserved nonce, A8.4) is required and must not hold <nonce>; a pack
#    with the marker or a nonce has both options =y and both "trial panic
#    reset:" and "panic-test:" strings in its Image; manifest panic_reset
#    on|off equals the marker, panic_test is "on" (the nonce is there) and
#    dtb_variant names the DTB's variant; the Image strings
#    agree with the config; no_console_suspend in bootargs; one
#    ramoops@fed10000, available (no status, or "okay"/"ok"), compatible
#    "ramoops" (what fs/pstore/ram.c and of_platform's reserved-memory
#    list match, strcasecmp on any entry), the only available node with
#    that compatible (ramoops probes once), reg, record-size, console-size,
#    pmsg-size, ftrace-size and ecc-size exactly as in the validated r13
#    trial DTB and no other property but compatible and status; no
#    ramoops.*, pstore.* or reserve_mem= parameter in bootargs or
#    CONFIG_CMDLINE (split as next_arg() does, '-' = '_' in names);
#    PSTORE_RAM=y, PSTORE_CONSOLE=y; daily_boot_sha256 64 hex; manifest
#    panic_test_nonce is the DTB's nonce; manifest step in STEPS, DTB
#    variant and marker, manifest dtb_variant and panic_reset as STEPS
#    gives for it; --step is required and = manifest step (without --pack
#    or in daily mode --step fails: there is no manifest step to bind);
#    sha256(Image) = TRIAL_IMAGE_SHA256 (the series' one trial Image).
# S3 (daily): both options not set (TRIAL_PANIC_RESET as an "is not set"
#    line; PANIC_TEST has no line when its dependency is off); the Image has
#    neither "trial panic reset:" nor "panic-test:"; the DTB has no
#    samsung,trial-panic-reset (property or compatible), no
#    crownlte,panic-test-nonce in any node and no samsung,trial-* or
#    crownlte,trial-* property.
# S4 (--pack): the pack holds recovery.img and manifest.json only, both
#    regular files (not symlinks); with --allow-build-dirs also exactly
#    loader-build.log (regular file), shim-out/ and shim-src/ (real
#    directories); nothing in the pack is a symlink pointing outside it, a
#    special file, a .tar, .tar.md5 or boot.img; recovery_sha256 =
#    sha256(recovery.img) = --expect-recovery-sha256; Image_sha256 and
#    dtb_sha256 equal the given Image and DTB; kernel_commit is the full
#    --commit (the Image banner's -g<hash>, SRC); recovery.img is an Android
#    boot image laid out exactly as pack-rom-ram.py writes it (Samsung v0
#    header, page 2048, the word at 40 is dt_size, not an AOSP
#    header_version 1-4; every header byte but kernel_size and the id as
#    in the parent RECOVERY image a8198be0...; kernel, ramdisk, second, dt
#    each from a page boundary, zero-padded to the next, all inside the
#    file, ramdisk, second and dt the parent's; then SEANDROIDENFORCE; then
#    only zeros; header id = SHA-1 of the sections and their sizes; file
#    size exactly the partition length 68149248); manifest
#    parent_recovery_sha256 and recovery_bytes say the same; its kernel part (the shim
#    loader) carries the exact bytes of the given Image and of the given
#    DTB, each exactly once (as the verify-su-r*.py scripts locate them);
#    manifest shim_commit is bbea9590 (the bounce back to BOOT; the
#    packer's default SHIM is older) and the loader is that shim's build:
#    it equals the r15 loader except the blobs in their linker-script
#    slots (.kernel/.dtb/.ramdisk ALIGN(4096), zero gaps), the u64 address
#    words relocated region by region (text, blobs, data, .bss, .stack),
#    the kernel/ramdisk/file length words, the ADRP + ADD/LDR/STR
#    immediates whose relocated targets match, the build date and the
#    8- or 16-byte .reloc_pad; anything else fails (an older shim, a
#    patched instruction, a string, an unrelocated pointer); the loader's
#    ramdisk slot is the validated trial ramdisk 2ff23fe1 (the packer's
#    default RAMDISK is the older delayed-UFS one, and its manifest hash
#    would match it), and manifest ramdisk_sha256 equals it too.
#
# Prints one PASS/FAIL/INFO/WAIVED line per assertion and a RESULT line.
# Exit 0: all pass. 1: an assertion failed. 2: usage or input error.
exec python3 -I - "$@" <<'PY'
import argparse, hashlib, json, os, re, stat, struct, subprocess, sys, zlib

ap = argparse.ArgumentParser(prog="check-panic-pack.sh")
ap.add_argument("--mode", choices=("trial", "daily"), required=True)
ap.add_argument("--config")
ap.add_argument("--image", required=True)
ap.add_argument("--dtb", required=True)
ap.add_argument("--src", required=True)
ap.add_argument("--commit", default="HEAD")
ap.add_argument("--vmlinux")
ap.add_argument("--waive", action="append", default=[])
ap.add_argument("--ledger-dir")
ap.add_argument("--pack")
ap.add_argument("--expect-recovery-sha256")
ap.add_argument("--allow-build-dirs", action="store_true")
ap.add_argument("--step")		# checked as an assertion (FAIL, not usage error)
ap.add_argument("--base-dtb", default="/mnt/ssd/int16-tools/ko-sleepu-r13/arch/arm64/boot/dts/"
                "exynos/exynos9810-crownlte-romram-v23a-int16-sleepu.dtb")
ap.add_argument("--ref-recovery", default="/mnt/ssd/host-builds/kernel-upgrade/rom-ram/"
                "pack-romram-int16-sleepu-r15/recovery.img")
ap.add_argument("--base-config", default="/mnt/ssd/int16-tools/ko-sleepu-r13/config")
a = ap.parse_args(sys.argv[1:])

results = []
def rep(ok, sec, what):
    tag = {True: "PASS", False: "FAIL", None: "INFO", "w": "WAIVED"}[ok]
    print("%-6s %s %s" % (tag, sec, what))
    if ok in (True, False):
        results.append(ok)

def die(msg):
    print("ERROR " + msg)
    sys.exit(2)

HEX64 = re.compile(r"[0-9a-f]{64}")
HEX16 = re.compile(r"[0-9a-f]{16}")
DIAG_COMPAT = "samsung,exynos9810-crownlte-diagnostic-restart"
MARKER = "samsung,trial-panic-reset"
NONCE = "crownlte,panic-test-nonce"
# ramoops@fed10000 exactly as in the validated r13 trial DTB
# (int16-tools/ko-sleepu-r13/arch/arm64/boot/dts/exynos/
# exynos9810-crownlte-romram-v23a-int16-sleepu.dtb, sha256 09d59e45...,
# also r14/r15): reg 0xfed10000/0x8000 in the reserved-memory bus's 2+1
# cells, one 0x4000 dump record beside the 0x4000 console, no pmsg,
# ftrace or ECC; no flags, mem-type, max-reason, unbuffered, no-dump-oops
RAMOOPS_R13 = (("reg", struct.pack(">3I", 0, 0xfed10000, 0x8000)),
               ("record-size", struct.pack(">I", 0x4000)),
               ("console-size", struct.pack(">I", 0x4000)),
               ("pmsg-size", struct.pack(">I", 0)),
               ("ftrace-size", struct.pack(">I", 0)),
               ("ecc-size", struct.pack(">I", 0)))
# The golden trial DTB (r13/r14/r15 sleepu); a trial DTB differs from it
# only by one A10 variant's removals, the marker and the nonce. A pack that
# needs another DT change updates this hash deliberately (and says why in
# the commit).
BASE_DTB_SHA256 = "09d59e45e192a3a19785983a8973ef1400df29e8f57883511118f551697c605e"
# A10 (design r8): the DTBs of this series are derived from the base by
# removing the unattended-sleep switches (exynos9810-crownlte-trial-
# sleepu.dtsi; base DTS lines sleepu.dts:1369, :2790-2791). No-sleep: no
# plan, no suspend on the charger, no deep sleep with a USB host. S2i: no
# plan; the p4 store drives the one suspend. Each entry: (node, property).
# VARIANTS and STEPS are plain literals: pack-panic.py reads them from here.
VARIANTS = {
    "no-sleep": (("/soc@0/usi@143600c0/i2c@14360000/battery-monitor@36",
                  "samsung,trial-suspend-on-charger"),
                 ("/exynos9810-sleep", "samsung,trial-deep-on-usb-host"),
                 ("/exynos9810-sleep", "samsung,trial-sleep-plan")),
    "s2i": (("/exynos9810-sleep", "samsung,trial-sleep-plan"),),
}
# A10.2 (design r8) run table, Pack column: step -> (dtb_variant,
# panic_reset). The only steps a trial pack may be built for.
STEPS = {
    "P0a": ("no-sleep", "off"),
    "P0x": ("no-sleep", "off"),
    "P0b": ("no-sleep", "on"),
    "P8": ("no-sleep", "off"),
    "N1": ("no-sleep", "on"),
    "N2": ("no-sleep", "on"),
    "P1": ("no-sleep", "on"),
    "P4": ("s2i", "on"),
}
# The golden config: the config embedded (IKCFG) in the validated r13 and
# r15 sleepu Images (int16-tools/ko-sleepu-r13 Image 3420a90f..., the r15
# pack's Image 280d9039..., sleep-r13-sol 80f45b2f3 / sleep-r14 3f6c1d9eb),
# byte-identical in both and to int16-tools/ko-sleepu-r13/config and
# arch/arm64/configs/crownlte-int14.config; this series is built on
# 80f45b2f3 with that config. sha256 of the extracted config:
BASE_CONFIG_SHA256 = "31502178e7cbac464a591cef191956efc5b71a086d42fa18821ed8dff6df7f7f"
# The only symbols whose CONFIG_ line may differ from the base config, and
# the value each must then have per mode ("is not set", "absent" = no line).
# Nothing else may differ: an option changed on purpose updates the base.
CFG_ALLOW = {
    # the trial panic route (A5 patch 2). Depends on EXYNOS9810_DIAGNOSTIC_
    # RESTART, SCSI_UFS_CROWNLTE_DIAGNOSTIC_RO and PM_SLEEP, all =y in the
    # base; selects nothing. A daily build of this source writes the
    # "is not set" line (the option exists; the base predates it).
    "CROWNLTE_TRIAL_PANIC_RESET": {"trial": "y", "daily": "is not set"},
    # the panic-test trigger (A8). Depends on the route, S3C2410_WATCHDOG=y,
    # SUSPEND and !PM_AUTOSLEEP, all as in the base; selects nothing. Daily:
    # no line (its dependency is off).
    "CROWNLTE_PANIC_TEST": {"trial": "y", "daily": "absent"},
    # the banner's -g<hash> that binds the Image to its source commit
    # (lead ruling (c)); the base has "# ... is not set"
    "LOCALVERSION_AUTO": {"trial": "y", "daily": "y"},
}
# The shim with the force-reset bounce back to BOOT (pack-rom-ram.py's
# default SHIM is an older build without it) and the validated r15 pack
# built from it: its loader is the reference the checked loader is
# compared with (laid out by uniLoader's linker script: .text, then
# .kernel, .dtb, .ramdisk each ALIGN(4096), then .rodata, drivers, .data,
# .got, .reloc_pad from ALIGN(8); linked at TEXT_BASE).
SHIM_COMMIT = "bbea9590ba9bf57c673cee723e4e6817c08cdea7"
REF_RECOVERY_SHA256 = "4d2ec529be1f0338853be3215d1002be2794110c94270b40264657689c856f12"
# The validated trial ramdisk (rom-ram/build-60/diagnostic-initramfs.cpio.gz,
# the r13/r14/r15 manifests' ramdisk_sha256, pack-su-r15.sh). pack-rom-ram.py
# without RAMDISK embeds its older delayed-UFS ramdisk (7703405b...) and
# records that blob's own hash, so the slot is pinned, not only compared
# with the manifest. A deliberate ramdisk change updates this hash.
RAMDISK_SHA256 = "2ff23fe1a0b7983ebd17c5b71cbd54d76b655937f75928f7c0cf86aa26a80a37"
# The one trial Image of the series (A10): /mnt/ssd/r13-opus-out
# arch/arm64/boot/Image built from f5c107e52 with the trial config
# 4746e466... (release 6.12.93-crownlte-diag-gf5c107e529a0). Every A10.2
# step runs on this Image. A deliberate new trial build updates this hash in
# its own commit, and every step already run is then re-run on the new Image.
TRIAL_IMAGE_SHA256 = "2a69b4fd6edffa39219cf48bec116ec44faca5dd56bad6d7dff803817fac1dae"
# (r15's uniLoader.o: .rodata at +34196128, .rodata+.data+.got 2448 bytes,
# .reloc_pad 16, .bss 0x7a238 from the file end, .stack at +34701312.)
REF = {"text": 45056, "kernel": (45056, 33677320), "dtb": (33726464, 61536),
       "ramdisk": (33792000, 404127), "tail": 34196128, "data": 2448, "size": 34198592,
       "bss": 0x7a238, "stack": 34701312}
TEXT_BASE = 0x87000000
COMMAND_LINE_SIZE = 2048		# arm64

def kernel_params(s):
    """(name, value or None) per parameter, split as kernel/params.c
    next_arg() splits the command line (quotes, first '=' not at 0)"""
    out, i = [], 0
    sp = " \t\n\v\f\r"
    while True:
        while i < len(s) and s[i] in sp:
            i += 1
        if i >= len(s):
            return out
        quoted = s[i] == '"'
        if quoted:
            i += 1
        in_q, eq, j = quoted, None, i
        while j < len(s) and not (s[j] in sp and not in_q):
            if eq is None and s[j] == "=" and j > i:
                eq = j
            if s[j] == '"':
                in_q = not in_q
            j += 1
        tok = s[i:j]
        if eq is None:
            name, val = tok, None
        else:
            name, val = s[i:eq], s[eq + 1:j]
            if val.startswith('"'):
                val = val[1:-1] if val.endswith('"') and len(val) > 1 else val[1:]
        if quoted and tok.endswith('"'):
            if val is None:
                name = name[:-1]
            elif not s[eq + 1:j].startswith('"'):
                val = val[:-1]
        if name == "--" and val is None:
            return out			# parse_args(): the rest is for init
        out.append((name, val))
        i = j + 1

# ---- inputs -------------------------------------------------------------
def lkind(p):
    """the type of p itself (lstat: a symlink is not followed)"""
    try:
        m = os.lstat(p).st_mode
    except OSError:
        return "missing"
    return ("regular file" if stat.S_ISREG(m) else "directory" if stat.S_ISDIR(m)
            else "symlink" if stat.S_ISLNK(m) else "special file")

# opening a FIFO or device would block or read the wrong thing: regular only
for opt, p in (("--config", a.config), ("--image", a.image), ("--dtb", a.dtb),
               ("--vmlinux", a.vmlinux)):
    if p is not None:
        try:
            if not stat.S_ISREG(os.stat(p).st_mode):
                die("%s %s: not a regular file" % (opt, p))
        except OSError as e:
            die(str(e))
try:
    given_cfg = open(a.config, "rb").read() if a.config else None
    image = open(a.image, "rb").read()
    dtb = open(a.dtb, "rb").read()
except OSError as e:
    die(str(e))

def ikconfig(d):
    """the config the Image carries: kernel/configs.c's "IKCFG_ST" + one gzip
    member + "IKCFG_ED" (scripts/extract-ikconfig); (bytes or None, text)"""
    n_st, n_ed = d.count(b"IKCFG_ST"), d.count(b"IKCFG_ED")
    if n_st != 1 or n_ed != 1:
        return None, "%d IKCFG_ST and %d IKCFG_ED markers, want exactly one each " \
            "(CONFIG_IKCONFIG=y)" % (n_st, n_ed)
    s = d.index(b"IKCFG_ST") + 8
    if d[s:s + 3] != b"\x1f\x8b\x08":
        return None, "no gzip member right after IKCFG_ST"
    z = zlib.decompressobj(31)
    try:
        c = z.decompress(d[s:], 8 << 20)
    except zlib.error as e:
        return None, "embedded config does not decompress (%s)" % e
    if not z.eof:
        return None, "embedded config gzip member truncated or larger than 8 MiB"
    e = len(d) - len(z.unused_data)
    if d[e:e + 8] != b"IKCFG_ED":
        return None, "the gzip member does not end at IKCFG_ED (%d bytes after it first)" % \
            (d.index(b"IKCFG_ED") - e if d.find(b"IKCFG_ED") >= e else -1)
    try:
        c.decode("ascii")
    except UnicodeError:
        return None, "embedded config is not ASCII text"
    return c, "IKCFG_ST at %d, %d gzip bytes, %d config bytes, sha256 %s" % \
        (s - 8, e - s, len(c), hashlib.sha256(c).hexdigest()[:16])

def parse_config(text):
    c, ns = {}, set()
    for l in text.decode("ascii", "replace").splitlines():
        m = re.match(r"CONFIG_(\w+)=(.*)$", l)
        if m:
            c[m.group(1)] = m.group(2)
        m = re.match(r"# CONFIG_(\w+) is not set$", l)
        if m:
            ns.add(m.group(1))
    return c, ns

emb_cfg, emb_txt = ikconfig(image)
# every config-derived check reads the Image's own config; without it the
# result is a FAIL whatever --config says (the lines below then only explain)
if emb_cfg is not None:
    cfg_src = "the Image's embedded config"
elif given_cfg is not None:
    cfg_src = "--config %s, NOT the Image's (unbound: explanation only)" % a.config
else:
    cfg_src = "no config at all (none embedded, no --config)"
cfg, notset = parse_config(emb_cfg if emb_cfg is not None else given_cfg or b"")

class FDT:
    """A flattened device tree as the kernel unflattens it: nodes in
    pre-order (the allnodes order), each with its properties in blob order
    (props, duplicates kept), the first value of each name (nodes: what
    of_find_property() returns), the duplicate names, the header fields
    and the /memreserve/ entries."""
    def __init__(self, d, what):
        try:
            self._parse(d, what)
        except (struct.error, ValueError, IndexError, UnicodeError) as e:
            die("%s: malformed flattened device tree (%s)" % (what, e))

    def _parse(self, d, what):
        if len(d) < 40 or struct.unpack(">I", d[:4])[0] != 0xd00dfeed:
            die("%s: not a flattened device tree" % what)
        (_, total, off_st, off_str, off_rsv, ver, lcv, cpu, sz_str, sz_st) = struct.unpack(">10I", d[:40])
        if total > len(d) or off_st + sz_st > total or off_str + sz_str > total:
            die("%s: truncated" % what)
        self.header = (("version", ver), ("last_comp_version", lcv), ("boot_cpuid_phys", cpu))
        self.memreserve, p = [], off_rsv
        while True:
            e = struct.unpack(">QQ", d[p:p + 16])
            p += 16
            if e == (0, 0):
                break
            self.memreserve.append(e)
        self.nodes, self.props, self.order, self.dups = {}, {}, [], []
        stack, p, end = [], off_st, off_st + sz_st
        def cstr(o, lim):
            z = d.index(b"\0", o, lim)
            return d[o:z].decode("ascii")
        while True:
            if p + 4 > end:
                die("%s: structure block has no FDT_END" % what)
            tag = struct.unpack(">I", d[p:p + 4])[0]
            p += 4
            if tag == 1:
                name = cstr(p, end)
                p = (p + len(name) + 1 + 3) & ~3
                path = "/" if not stack else (stack[-1].rstrip("/") + "/" + name)
                if path in self.nodes:
                    die("%s: duplicate node %s" % (what, path))
                stack.append(path)
                self.nodes[path], self.props[path] = {}, []
                self.order.append(path)		# pre-order = the kernel's allnodes order
            elif tag == 2:
                stack.pop()
            elif tag == 3:
                ln, no = struct.unpack(">II", d[p:p + 8])
                p += 8
                if not stack or p + ln > end or no >= sz_str:
                    die("%s: bad property record" % what)
                name, val = cstr(off_str + no, off_str + sz_str), d[p:p + ln]
                if name in self.nodes[stack[-1]]:
                    self.dups.append("%s:%s" % (stack[-1], name))
                else:
                    self.nodes[stack[-1]][name] = val	# the first one, as the kernel finds it
                self.props[stack[-1]].append((name, val))
                p = (p + ln + 3) & ~3
            elif tag == 4:
                pass
            elif tag == 9:
                if stack:
                    die("%s: FDT_END inside a node" % what)
                break
            else:
                die("%s: bad FDT tag %#x" % (what, tag))

fdt = FDT(dtb, a.dtb)
nodes, order = fdt.nodes, fdt.order

def strlist(v):
    return [s.decode("ascii", "replace") for s in v.split(b"\0")[:-1]] if v else []

def available(path):
    """of_device_is_available(): no status, or status "okay"/"ok" (C string)"""
    st = nodes[path].get("status")
    if st is None:
        return True
    return len(st) > 0 and st.split(b"\0")[0] in (b"okay", b"ok")

def compatible(path, c):
    """__of_device_is_compatible(): any compatible string, strcasecmp"""
    return any(s.lower() == c.lower() for s in strlist(nodes[path].get("compatible")))

def parent(path):
    return "/" if path.count("/") == 1 else path.rsplit("/", 1)[0]

def bus_cells(path, prop):
    """of_bus_n_{addr,size}_cells(): this node or the nearest ancestor, default 1"""
    while True:
        v = nodes[path].get(prop)
        if v is not None and len(v) >= 4:
            return struct.unpack(">I", v[:4])[0]
        if path == "/":
            return 1
        path = parent(path)

def n_cells(path, prop):
    """of_n_{addr,size}_cells(np): starts at the parent"""
    return bus_cells(parent(path) if path != "/" else path, prop)

def number(words):
    v = 0
    for w in words:
        v = ((v << 32) | w) & ((1 << 64) - 1)	# of_read_number(): u64
    return v

def translate(path, addr):
    """__of_translate_address() for default buses; None if untranslatable"""
    dev = parent(path)			# the bus the node sits on
    na = n_cells(path, "#address-cells")
    ns = n_cells(path, "#size-cells")
    while dev != "/":			# the root bus needs no translation
        pna, pns = n_cells(dev, "#address-cells"), n_cells(dev, "#size-cells")
        if na == 3 or pna == 3 or dev.rsplit("/", 1)[-1].split("@")[0] == "isa":
            return None			# PCI/ISA/flags buses: not modelled, fail closed
        rng = nodes[dev].get("ranges")
        if rng is None:
            return None			# no ranges: cannot translate
        if len(rng) != 0:		# empty ranges: identity
            one = na + pna + ns
            w = struct.unpack(">%dI" % (len(rng) // 4), rng[:len(rng) // 4 * 4])
            for i in range(0, len(w) - one + 1, one):
                cp, pp, s = number(w[i:i + na]), number(w[i + na:i + na + pna]), \
                    number(w[i + na + pna:i + one])
                if cp <= addr < cp + s:
                    addr = (pp + addr - cp) & ((1 << 64) - 1)
                    break
            else:
                return None
        na, ns = pna, pns
        dev = parent(dev)
    return addr

def reg_one(path):
    """the kernel's reg test: of_property_count_u32_elems(reg) == na + ns,
    of_address_to_resource(np, 0); returns (ok, text)"""
    na, ns = n_cells(path, "#address-cells"), n_cells(path, "#size-cells")
    v = nodes[path].get("reg")
    if v is None:
        return False, "no reg"
    if len(v) % 4 or len(v) // 4 != na + ns:
        return False, "%d bytes, want exactly one entry of %d+%d cells" % (len(v), na, ns)
    w = struct.unpack(">%dI" % (na + ns), v)
    addr, size = translate(path, number(w[:na])), number(w[na:])
    if addr is None:
        return False, "not translatable"
    return (addr, size) == (0x14060000, 0x4000), "%#x/%#x" % (addr, size)

def reg0(path):
    """first (address, size) of reg (ramoops; no translation needed at the root)"""
    ac, sc = n_cells(path, "#address-cells"), n_cells(path, "#size-cells")
    v = nodes[path].get("reg", b"")
    if len(v) < 4 * (ac + sc):
        return None
    w = struct.unpack(">%dI" % (ac + sc), v[:4 * (ac + sc)])
    return number(w[:ac]), number(w[ac:])

def golden_diff(t, b, removed):
    """every difference of the trial DTB t from the base DTB b with the
    (node, property) pairs `removed` taken out, but the marker (empty) on
    b's selected diagnostic-restart node and the nonce (16 lowercase hex)
    in /chosen; and that node's path"""
    out = []
    bdiag = next((n for n in b.order if any(s.lower() == DIAG_COMPAT for s in
                                            strlist(b.nodes[n].get("compatible")))), None)
    for (k, tv), (_, bv) in zip(t.header, b.header):
        if tv != bv:
            out.append("header %s %#x, base %#x" % (k, tv, bv))
    if t.memreserve != b.memreserve:
        out.append("/memreserve/ %s, base %s" % (["%#x/%#x" % e for e in t.memreserve],
                                                 ["%#x/%#x" % e for e in b.memreserve]))
    for x in t.dups:
        out.append("duplicate property %s" % x)
    tset, bset = set(t.order), set(b.order)
    for n in t.order:
        if n not in bset:
            out.append("extra node %s" % n)
    for n in b.order:
        if n not in tset:
            out.append("missing node %s" % n)
    common_t = [n for n in t.order if n in bset]
    common_b = [n for n in b.order if n in tset]
    if common_t != common_b:
        i = next(i for i, (x, y) in enumerate(zip(common_t, common_b)) if x != y)
        out.append("node order differs from %s (base has %s there)" % (common_t[i], common_b[i]))
    def show(v):
        return v.hex() if len(v) <= 24 else "%s... (%d bytes)" % (v[:24].hex(), len(v))
    for n in common_b:
        tp = []
        for nm, v in t.props[n]:
            if n == bdiag and nm == MARKER:
                if v != b"":
                    out.append("%s:%s not empty (%s)" % (n, nm, show(v)))
                continue
            if n == "/chosen" and nm == NONCE:
                if not (len(v) == 17 and v[16:] == b"\0" and HEX16.fullmatch(v[:16].decode("ascii", "replace"))):
                    out.append("%s:%s not 16 lowercase hex (%r)" % (n, nm, v))
                continue
            tp.append((nm, v))
        bp = [(nm, v) for nm, v in b.props[n] if (n, nm) not in removed]
        if tp == bp:
            continue
        tn, bn = [x for x, _ in tp], [x for x, _ in bp]
        td, bdd = dict(reversed(tp)), dict(reversed(bp))
        for nm in tn:
            if nm not in bdd:
                out.append("%s: extra property %s = %s" % (n, nm, show(td[nm])))
        for nm in bn:
            if nm not in td:
                out.append("%s: missing property %s (base %s)" % (n, nm, show(bdd[nm])))
            elif td[nm] != bdd[nm]:
                out.append("%s: %s = %s, base %s" % (n, nm, show(td[nm]), show(bdd[nm])))
        if [x for x in tn if x in bdd] != [x for x in bn if x in td]:
            out.append("%s: property order differs from the base" % n)
    return out, bdiag

# the guard's node: of_find_compatible_node() = the first in DT order
diag = next((n for n in order if compatible(n, DIAG_COMPAT)), None)
diag_on = diag is not None and available(diag)
marker_props = [n for n in order if MARKER in nodes[n]]
marker_on = diag_on and MARKER in nodes[diag]
stray = [n for n in marker_props if not (diag_on and n == diag)]
marker_nodes = [n for n in order if compatible(n, MARKER)]
chosen = nodes.get("/chosen", {})
nonce_raw = chosen.get(NONCE)
nonce_nodes = [n for n in order if NONCE in nodes[n]]
psci = strlist(nodes.get("/psci", {}).get("compatible"))

# The pack: every path's type first; only regular files are ever opened.
manifest = None
pack_kind = {}
if a.pack:
    pack_kind["."] = lkind(a.pack)
    for x in ("manifest.json", "recovery.img"):
        pack_kind[x] = lkind(os.path.join(a.pack, x)) if pack_kind["."] == "directory" else "unread"
    if pack_kind["manifest.json"] != "regular file":
        manifest = ValueError("manifest.json is a %s: not read" % pack_kind["manifest.json"])
    else:
        try:
            with open(os.path.join(a.pack, "manifest.json")) as f:
                manifest = json.load(f)
        except (OSError, ValueError) as e:
            manifest = e

def mget(key):
    return manifest.get(key) if isinstance(manifest, dict) else None

# ---- the config ---------------------------------------------------------
S = "CFG"
rep(emb_cfg is not None, S, "the Image carries its build config (CONFIG_IKCONFIG=y): %s" % emb_txt)
if given_cfg is not None:
    if emb_cfg is None:
        rep(False, S, "--config %s equals the Image's embedded config: not checked (none embedded)" % a.config)
    else:
        same = given_cfg == emb_cfg
        dif = []
        if not same:
            gc, gn = parse_config(given_cfg)
            for o in sorted(set(gc) | set(cfg) | gn | notset):
                gv = gc.get(o, "is not set" if o in gn else "absent")
                ev = cfg.get(o, "is not set" if o in notset else "absent")
                if gv != ev:
                    dif.append("CONFIG_%s %s, embedded %s" % (o, gv, ev))
        rep(same, S, "--config %s is byte-identical to the Image's embedded config%s" %
            (a.config, "" if same else " (" + ("; ".join(dif[:6]) + (" ..." if len(dif) > 6 else "")
                                               if dif else "same options, other bytes") + ")"))
rep(None, S, "config-derived checks read %s" % cfg_src)

def cfg_lines(text):
    """every CONFIG_ line as Kconfig writes it: {symbol: value, or "is not
    set"}, and the symbols that have more than one line"""
    d, dup = {}, []
    for l in text.decode("ascii", "replace").splitlines():
        m = re.match(r"CONFIG_(\w+)=(.*)$", l) or re.match(r"# CONFIG_(\w+) (is not set)$", l)
        if m:
            if m.group(1) in d:
                dup.append(m.group(1))
            d[m.group(1)] = m.group(2)
    return d, dup

def cfmt(v):
    return v if v in ("absent", "is not set") else "=" + v

def cline(sym, v):
    """CONFIG_X=v, CONFIG_X is not set, CONFIG_X absent"""
    return "CONFIG_%s%s%s" % (sym, "" if v not in ("absent", "is not set") else " ", cfmt(v))

# the golden config (lead ruling (b)): the Image's embedded config is the
# validated base config but the CFG_ALLOW symbols, each at its mode's value
base_cfg = None
bck = lkind(a.base_config)
if bck != "regular file":
    rep(False, S, "base config --base-config %s is a regular file (%s)" % (a.base_config, bck))
else:
    try:
        bc = open(a.base_config, "rb").read()
    except OSError as e:
        die(str(e))
    bh = hashlib.sha256(bc).hexdigest()
    rep(bh == BASE_CONFIG_SHA256, S, "base config %s is the validated r13/r15 embedded config (sha256 %s)" %
        (a.base_config, BASE_CONFIG_SHA256[:16] if bh == BASE_CONFIG_SHA256 else bh + " != " + BASE_CONFIG_SHA256))
    base_cfg = bc if bh == BASE_CONFIG_SHA256 else None
GCFG = "the Image's embedded config equals the validated base config"
if emb_cfg is None or base_cfg is None:
    rep(False, S, "%s: not compared (%s)" % (GCFG, "no embedded config" if emb_cfg is None
                                             else "no validated base config"))
else:
    ec, edup = cfg_lines(emb_cfg)
    bcl, _ = cfg_lines(base_cfg)
    cdif, callow = ["CONFIG_%s has more than one line" % x for x in sorted(set(edup))], []
    for sym in sorted(set(ec) | set(bcl)):
        ev, bv = ec.get(sym, "absent"), bcl.get(sym, "absent")
        if sym in CFG_ALLOW:
            want = CFG_ALLOW[sym][a.mode]
            if ev != want:
                cdif.append("%s, the %s allowlist entry wants %s (base %s)" %
                            (cline(sym, ev), a.mode, cfmt(want), cfmt(bv)))
            elif ev != bv:
                callow.append(cline(sym, ev))
        elif ev != bv:
            cdif.append("%s, base %s" % (cline(sym, ev), cfmt(bv)))
    for x in cdif[:40]:
        rep(False, S, "golden config: %s" % x)
    if len(cdif) > 40:
        rep(False, S, "golden config: ... and %d more differences" % (len(cdif) - 40))
    rep(not cdif, S, "%s %s in every CONFIG_ line (%d symbols) except the %s allowlist (differing as "
        "allowed: %s)%s" % (GCFG, BASE_CONFIG_SHA256[:16], len(set(ec) | set(bcl)), a.mode,
                            ", ".join(callow) or "none", "" if not cdif else ": %d differences" % len(cdif)))

# ---- S1 -----------------------------------------------------------------
S = "S1"
rep("MODULES" in notset, S, "config: # CONFIG_MODULES is not set")
for o in ("POWER_RESET_SYSCON", "SYSCON_REBOOT_MODE", "KEXEC", "KEXEC_FILE",
          "KEXEC_CORE", "CRASH_DUMP", "EFI", "KGDB", "ARM64_PSEUDO_NMI"):
    v = cfg.get(o)
    rep(v not in ("y", "m"), S, "config: CONFIG_%s neither =y nor =m (%s)" %
        (o, "=" + v if v is not None else "absent or not set"))
rep("PM_AUTOSLEEP" in notset, S, "config: # CONFIG_PM_AUTOSLEEP is not set")
rep(b"syscon-reboot" not in image, S, "Image: no syscon-reboot driver string")

# restart handlers at priority >= 255 in the sources at REV
def git(*args):
    r = subprocess.run(["git", "-C", a.src] + list(args), capture_output=True, text=True)
    if r.returncode not in (0, 1):
        die("git %s: %s" % (" ".join(args), r.stderr.strip()))
    return r.stdout

try:
    rev = git("rev-parse", "--verify", a.commit + "^{commit}").strip()
except Exception as e:
    die(str(e))
if not rev:
    die("--commit %s: not a commit in %s" % (a.commit, a.src))
rep(None, S, "source commit %s" % rev)

# Image <-> source (lead ruling (c)): with CONFIG_LOCALVERSION_AUTO=y,
# scripts/setlocalversion ends the release with -g<12 hex of HEAD> and adds
# -dirty for uncommitted changes; init/version*.c print it in every
# "Linux version <release> (" banner. One release, hash a prefix of --commit.
banners = sorted(set(m.group(1).decode("ascii", "replace") for m in
                     re.finditer(rb"Linux version (\S+) \(", image)))
rel = banners[0] if len(banners) == 1 else None
bm = re.fullmatch(r".*-g([0-9a-f]{12,40})", rel) if rel else None
rep(len(banners) == 1, "SRC", "Image banners name one release (%s)" % (", ".join(banners) or "no 'Linux version' banner"))
rep(rel is not None and "dirty" not in rel, "SRC", "Image release %s has no -dirty (built from a clean tree)" % rel)
rep(bm is not None and rev.startswith(bm.group(1)), "SRC", "Image release %s ends in -g<hash> with <hash> a prefix "
    "of --commit %s (CONFIG_LOCALVERSION_AUTO=y; the Image is built from that commit)" % (rel, rev))
if a.mode == "trial":
    # A10: one trial Image for the whole series (a rebuild, even of the
    # same commit and config, is another Image: re-pin and re-run)
    ih0 = hashlib.sha256(image).hexdigest()
    rep(ih0 == TRIAL_IMAGE_SHA256, "SRC", "trial Image is the series' pinned trial Image %s (sha256 %s)" %
        (TRIAL_IMAGE_SHA256[:16], ih0[:16] if ih0 == TRIAL_IMAGE_SHA256 else ih0))

def elf_sections(d):
    """section headers of a 64-bit LE ELF, or None"""
    if d[:4] != b"\x7fELF" or d[4] != 2 or d[5] != 1:
        return None
    shoff = struct.unpack_from("<Q", d, 0x28)[0]
    shentsize, shnum = struct.unpack_from("<HH", d, 0x3a)
    return [struct.unpack_from("<IIQQQQIIQQ", d, shoff + i * shentsize) for i in range(shnum)]

def elf_build_id_note(d, secs):
    """the whole GNU build-id note (header, name, desc)"""
    for sh in secs:
        if sh[1] != 7:			# SHT_NOTE
            continue
        p, end = sh[4], sh[4] + sh[5]
        while p + 12 <= end:
            namesz, descsz, typ = struct.unpack_from("<III", d, p)
            dp = p + 12 + ((namesz + 3) & ~3)
            if typ == 3 and d[p + 12:p + 12 + namesz] == b"GNU\0" and descsz >= 16:
                return d[p:dp + descsz]
            p = dp + ((descsz + 3) & ~3)
    return None

def elf_symbols(d, secs):
    """(names, entries, locals, tables): names of all defined symbols in
    the SHT_SYMTAB sections (local and global; a compiler suffix such as
    foo.llvm.123 or foo.cold also adds the bare name), how many defined
    entries there are and how many of those are local, and how many
    SHT_SYMTAB sections with an SHT_STRTAB there are (.dynsym is not read:
    it holds exported symbols only)"""
    names, nent, nloc, tables = set(), 0, 0, 0
    for sh in secs:
        if sh[1] != 2:			# SHT_SYMTAB
            continue
        if not 0 < sh[6] < len(secs) or secs[sh[6]][1] != 3:	# sh_link -> SHT_STRTAB
            continue
        tables += 1
        stro, ent = secs[sh[6]][4], sh[9] or 24
        for p in range(sh[4], sh[4] + sh[5] - ent + 1, ent):
            st_name, info = struct.unpack_from("<IB", d, p)
            shndx = struct.unpack_from("<H", d, p + 6)[0]
            if shndx == 0 or (info & 0xf) in (3, 4):	# undefined, SECTION, FILE
                continue
            n = d[stro + st_name:d.index(b"\0", stro + st_name)].decode("ascii", "replace")
            names.add(n)
            names.add(n.split(".")[0])
            nent += 1
            nloc += (info >> 4) == 0	# STB_LOCAL
    return names, nent, nloc, tables

# Symbols every vmlinux of this series links (with the option that builds
# them in): if one is missing the symbol table is incomplete (stripped), and
# an absent symbol proves nothing.
ANCHORS = (("diagnostic_guard", "EXYNOS9810_DIAGNOSTIC_RESTART"),
           ("diagnostic_restart_guard", "EXYNOS9810_DIAGNOSTIC_RESTART"),
           ("watchdog_restart_notifier", "WATCHDOG"),
           ("s3c2410wdt_restart", "S3C2410_WATCHDOG"))

# The vmlinux symbol table decides what is linked, and only for the vmlinux
# whose build-id the Image carries (no archive or object list is trusted).
syms = None
if a.vmlinux:
    try:
        vd = open(a.vmlinux, "rb").read()
    except OSError as e:
        die(str(e))
    secs = elf_sections(vd)
    note = elf_build_id_note(vd, secs) if secs else None
    if note is None:
        why = "not a 64-bit ELF with a GNU build-id note"
    elif note not in image:
        why = "the Image does not contain build-id %s" % note[-20:].hex()
    else:
        why = None
        syms, nent, nloc, tables = elf_symbols(vd, secs)
    del vd
    if why:
        rep(False, S, "--vmlinux %s belongs to the checked Image: %s; every registration "
            "counts as linked" % (a.vmlinux, why))
    else:
        rep(True, S, "--vmlinux %s belongs to the checked Image (its build-id %s is in the "
            "Image)" % (a.vmlinux, note[-20:].hex()))
        # absence in the table means "not linked" only for a complete table
        gaps = []
        if not tables or not syms:
            gaps.append("no .symtab")
        elif not nloc:
            gaps.append("no local symbols (stripped)")
        for sym, opt in ANCHORS:
            if cfg.get(opt) != "y":
                gaps.append("anchor %s: CONFIG_%s not =y" % (sym, opt))
            elif sym not in syms:
                gaps.append("anchor %s missing" % sym)
        rep(not gaps, S, "--vmlinux symbol table complete: .symtab with %d defined symbols (%d local), "
            "anchors %s%s" % (nent, nloc, ", ".join(s for s, _ in ANCHORS),
                              "" if not gaps else " (" + "; ".join(gaps) +
                              "): every registration counts as linked"))
        if gaps:
            syms = None

def linked(names):
    """None: the symbols could not be named -> linked; else any present"""
    return syms is None or names is None or any(n in syms for n in names)

def grep_files(ident_re):
    """.c files at REV mentioning an identifier (calls parsed from the text)"""
    return sorted(set(l.split(":", 2)[1] for l in
                      git("grep", "-n", "-E", ident_re, rev, "--", "*.c").splitlines() if l))

SYMS = {"INT_MAX": 2**31 - 1, "SYS_OFF_PRIO_PLATFORM": -256, "SYS_OFF_PRIO_LOW": -128,
        "SYS_OFF_PRIO_DEFAULT": 0, "SYS_OFF_PRIO_HIGH": 192, "SYS_OFF_PRIO_FIRMWARE": 224}

def evalprio(e):
    e = e.strip()
    m = re.fullmatch(r"\(?\s*([A-Za-z_]\w*|0x[0-9a-fA-F]+|\d+)\s*(?:([-+])\s*(\d+))?\s*\)?", e)
    if not m:
        return None
    t = m.group(1)
    v = SYMS.get(t) if not t[0].isdigit() else int(t, 0)
    if v is None:
        return None
    if m.group(2):
        v = v - int(m.group(3)) if m.group(2) == "-" else v + int(m.group(3))
    return v

def call_args(text, start):
    """top-level arguments of the call whose '(' is at text[start]"""
    depth, cur, args, i = 0, "", [], start
    while i < len(text):
        c = text[i]
        if c == "(":
            depth += 1
            if depth > 1:
                cur += c
        elif c == ")":
            depth -= 1
            if depth == 0:
                args.append(cur)
                return [x.strip() for x in args]
            cur += c
        elif c == "," and depth == 1:
            args.append(cur)
            cur = ""
        else:
            cur += c
        i += 1
    return None

PRIO = r"\.\s*priority\s*=\s*"
def nb_priority(text, nb):
    """priority of a notifier_block named by register_restart_handler's argument"""
    m = re.fullmatch(r"&\s*([A-Za-z_]\w*)", nb)
    found = []
    if m:
        name = m.group(1)
        for s in re.finditer(r"\b%s\s*=\s*\{(.*?)\}\s*;" % re.escape(name), text, re.S):
            found += re.findall(PRIO + r"([^,\n}]+)", s.group(1))
        found += re.findall(r"\b%s\s*%s([^;]+);" % (re.escape(name), PRIO), text)
    else:
        m = re.fullmatch(r"&\s*[\w\s>.\-]*?(?:->|\.)\s*(\w+)", nb)
        if m:
            found += re.findall(r"(?:->|\.)\s*%s\s*%s([^;]+);" % (re.escape(m.group(1)), PRIO), text)
    return found

IDENT = r"[A-Za-z_]\w*"

def ident_of(e):
    """the identifier of `name` or `&name`, else None"""
    m = re.fullmatch(r"&?\s*(%s)" % IDENT, e.strip())
    return {m.group(1)} if m else None

def notifier_calls(text, member):
    """notifier_call functions assigned to a notifier_block member `member`"""
    s = set(re.findall(r"\b%s\s*\.\s*notifier_call\s*=\s*&?\s*(%s)\b" % (re.escape(member), IDENT), text))
    for b in re.finditer(r"\.\s*%s\s*=\s*\{(.*?)\}" % re.escape(member), text, re.S):
        s |= set(re.findall(r"\.\s*notifier_call\s*=\s*&?\s*(%s)\b" % IDENT, b.group(1)))
    return s or None

def watchdog_prio():
    """watchdog_core: the highest watchdog_set_restart_priority() in linked
    drivers (linked: a .restart op of the file is in the vmlinux)"""
    vals = []
    for f in grep_files(r"watchdog_set_restart_priority"):
        if f == "drivers/watchdog/watchdog_core.c":
            continue
        text = git("show", "%s:%s" % (rev, f))
        if not linked(set(re.findall(r"\.\s*restart\s*=\s*&?\s*(%s)\b" % IDENT, text)) or None):
            continue
        for m in re.finditer(r"\bwatchdog_set_restart_priority\s*\(", text):
            args = call_args(text, m.end() - 1)
            v = evalprio(args[1]) if args and len(args) == 2 else None
            if v is None:
                return None, "%s:%d unresolved" % (f, text.count("\n", 0, m.start()) + 1)
            vals.append(v)
    return max(vals + [0]), "watchdog_set_restart_priority() in linked drivers, default 0"

files = grep_files(r"register_restart_handler|register_prioritized_restart_handler|"
                   r"register_sys_off_handler|SYS_OFF_MODE_RESTART")
DT_ONLY = {"drivers/mmc/core/pwrseq_emmc.c": "mmc-pwrseq-emmc"}
GUARD = ("drivers/soc/samsung/exynos9810-diagnostic-restart.c", "&diagnostic_guard")
waivers = set(a.waive)
bad = 0
nlinked = 0
for f in files:
    if f == "kernel/reboot.c" or not f.endswith(".c"):
        continue			# the API itself
    text = git("show", "%s:%s" % (rev, f))
    for m in re.finditer(r"\b(devm_)?(register_restart_handler|register_sys_off_handler|"
                         r"register_prioritized_restart_handler)\s*\(", text):
        line = text.count("\n", 0, m.start()) + 1
        args = call_args(text, m.end() - 1)
        where = "%s:%d" % (f, line)
        fn, devm = m.group(2), bool(m.group(1))
        if args is None:
            bad += 1
            rep(False, S, "restart handler %s: call not parsed" % where)
            continue
        if devm:
            args = args[1:]
        if not args or not args[0]:
            bad += 1
            rep(False, S, "restart handler %s: no arguments parsed" % where)
            continue
        # the symbol the registration puts in the image (None: not nameable)
        if fn == "register_sys_off_handler":
            if re.sub(r"\s", "", args[0]) != "SYS_OFF_MODE_RESTART":
                continue
            exprs, label = [args[1] if len(args) > 1 else ""], args[1] if len(args) > 1 else "?"
            names = ident_of(args[2]) if len(args) > 2 else None
        elif fn == "register_prioritized_restart_handler":
            exprs, label = [args[0]], args[0]
            names = ident_of(args[1]) if len(args) > 1 else None
        elif devm:			# devm_register_restart_handler(): default
            exprs, label = ["SYS_OFF_PRIO_DEFAULT"], "default"
            names = ident_of(args[0])
        else:
            if (f, re.sub(r"\s", "", args[0])) == GUARD:
                rep(None, S, "restart handler %s %s: the diagnostic guard (255)" % (where, args[0]))
                continue
            exprs, label = nb_priority(text, args[0]), args[0]
            names = ident_of(args[0])
            if names is None:
                m = re.fullmatch(r"&\s*[\w\s>.\-\[\]]*?(?:->|\.)\s*(\w+)", args[0])
                names = notifier_calls(text, m.group(1)) if m else None
            if f == "drivers/watchdog/watchdog_core.c" and linked(names):
                v, why = watchdog_prio()
                exprs = [str(v)] if v is not None else []
                label = "%s (%s)" % (args[0], why)
        if not linked(names):
            rep(None, S, "restart handler %s %s: not linked (no %s in the vmlinux)" %
                (where, label, "/".join(sorted(names))))
            continue
        nlinked += 1
        vals = [evalprio(e) for e in exprs]
        if not vals or None in vals:
            bad += 1
            rep(False, S, "restart handler %s %s: priority not resolved (%s)" %
                (where, label, ", ".join(exprs) or "no .priority found"))
            continue
        prio = max(vals)
        key = "%s:%s" % (f, re.sub(r"\s", "", args[0]).lstrip("&"))
        if prio < 255:
            rep(None, S, "restart handler %s %s: priority %d" % (where, label, prio))
        elif f in DT_ONLY and not any(compatible(n, DT_ONLY[f]) for n in order if available(n)):
            rep(None, S, "restart handler %s %s: priority %d, registered only with a "
                "%s node, none in the DTB" % (where, label, prio, DT_ONLY[f]))
        elif key in waivers:
            rep("w", S, "restart handler %s %s: priority %d (--waive %s)" % (where, label, prio, key))
        else:
            bad += 1
            rep(False, S, "restart handler %s %s: priority %d >= 255 (waiver key %s)" %
                (where, label, prio, key))
rep(bad == 0, S, "no restart handler at priority >= 255 other than the guard (%s)" %
    ("every registration counted as linked" if syms is None else
     "%d registrations linked by the vmlinux symbol table" % nlinked))
rep(None, S, "DTB /psci compatible: %s" % (", ".join(psci) or "(none)"))
if a.pack:
    mp = mget("psci_compatible")
    mp = [mp] if isinstance(mp, str) else mp
    rep(mp == psci, S, "manifest psci_compatible %r equals the DTB's" % (mp,))

# ---- S2 / S3 --------------------------------------------------------------
has_trial_str = b"trial panic reset:" in image
has_pt_str = b"panic-test:" in image
rep(None, "S2" if a.mode == "trial" else "S3", "diagnostic-restart node (kernel selection): %s, %s; "
    "marker %s" % (diag or "none", "available" if diag_on else "not available",
                   "on" if marker_on else "off"))
rep(not fdt.dups, "S2" if a.mode == "trial" else "S3", "DTB: no property name twice in a node (the kernel "
    "reads the first; this check reads the first too)%s" %
    (" (" + ", ".join(fdt.dups[:6]) + ")" if fdt.dups else ""))
if a.mode == "trial":
    S = "S2"
    rep(not marker_props or cfg.get("CROWNLTE_TRIAL_PANIC_RESET") == "y", S,
        "%s in DTB (%s) => CONFIG_CROWNLTE_TRIAL_PANIC_RESET=y (%s)" %
        (MARKER, ", ".join(marker_props) or "none", cfg.get("CROWNLTE_TRIAL_PANIC_RESET", "not set")))
    # the gate: the validated base trial DTB plus the marker and the nonce
    base = None
    bk = lkind(a.base_dtb)
    if bk != "regular file":
        rep(False, S, "base trial DTB --base-dtb %s is a regular file (%s): golden diff not run" % (a.base_dtb, bk))
    else:
        try:
            bd = open(a.base_dtb, "rb").read()
        except OSError as e:
            die(str(e))
        ok = hashlib.sha256(bd).hexdigest() == BASE_DTB_SHA256
        rep(ok, S, "base trial DTB %s is the validated r13/r14/r15 DTB (sha256 %s)" %
            (a.base_dtb, BASE_DTB_SHA256[:16] if ok else hashlib.sha256(bd).hexdigest() + " != " + BASE_DTB_SHA256))
        base = FDT(bd, a.base_dtb) if ok else None
    dtb_variant = None
    if base is not None:
        # every removal names one property the base has (it is pinned; a
        # wrong table here would silently weaken the variants)
        missing = ["%s:%s" % r for v in VARIANTS.values() for r in v if r[1] not in base.nodes.get(r[0], {})]
        rep(not missing, S, "A10 variant removals exist in the base DTB%s" %
            (" (missing: " + ", ".join(missing) + ")" if missing else ""))
        gds = {v: golden_diff(fdt, base, set(VARIANTS[v])) for v in VARIANTS}
        match = [v for v in VARIANTS if not gds[v][0]] if not missing else []
        dtb_variant = match[0] if len(match) == 1 else None
        mv = mget("dtb_variant")
        shown = dtb_variant or (mv if mv in VARIANTS else min(VARIANTS, key=lambda v: (len(gds[v][0]), v)))
        gd, base_diag = gds[shown]
        rep(None, S, "golden DTB diff against the %s variant (%s; %s)" %
            (shown, "the DTB's" if dtb_variant else "the manifest's dtb_variant" if mv == shown
             else "the closer one", "removed: " + ", ".join("%s:%s" % r for r in VARIANTS[shown])))
        for x in gd[:40]:
            rep(False, S, "golden: %s" % x)
        if len(gd) > 40:
            rep(False, S, "golden: ... and %d more differences" % (len(gd) - 40))
        rep(dtb_variant is not None, S, "DTB structurally identical to the base trial DTB %s with exactly one "
            "A10 variant's removals (%s) (header, /memreserve/, every node in order, every property: "
            "name, value, order, no duplicate) except %s:%s (empty) and /chosen:%s (16 hex)%s" %
            (BASE_DTB_SHA256[:16], dtb_variant or "none: " + " / ".join("%s %d differences" % (v, len(gds[v][0]))
                                                                   for v in sorted(VARIANTS)),
             base_diag, MARKER, NONCE, "" if not gd else ": %d differences" % len(gd)))
    rep(diag_on, S, "the guard's diagnostic-restart node is available (%s)" % (diag or "none"))
    rep(not stray, S, "%s only on the guard's available diagnostic-restart node%s" %
        (MARKER, " (also on: " + ", ".join(stray) + ")" if stray else ""))
    rep(not marker_nodes, S, "no node compatible %s (the marker is a property)%s" %
        (MARKER, ": " + ", ".join(marker_nodes) if marker_nodes else ""))
    if marker_on:
        rep(len(nodes[diag][MARKER]) == 0, S, "marker %s:%s is an empty boolean property (%d bytes)" %
            (diag, MARKER, len(nodes[diag][MARKER])))
        ok, txt = reg_one(diag)
        rep(ok, S, "marker node %s reg is exactly one entry 0x14060000/0x4000 (%s)" % (diag, txt))
    stray_nonce = [n for n in nonce_nodes if n != "/chosen"]
    rep(not stray_nonce, S, "%s only in /chosen%s" %
        (NONCE, " (also in: " + ", ".join(stray_nonce) + ")" if stray_nonce else ""))
    # a pack that can arm (marker) or carries a trigger nonce is a trial pack
    if marker_props or nonce_nodes or marker_nodes:
        both = cfg.get("CROWNLTE_TRIAL_PANIC_RESET") == "y" and cfg.get("CROWNLTE_PANIC_TEST") == "y"
        rep(both, S, "marker or nonce in the DTB => trial config: CONFIG_CROWNLTE_TRIAL_PANIC_RESET=y "
            "and CONFIG_CROWNLTE_PANIC_TEST=y (%s, %s)" %
            (cfg.get("CROWNLTE_TRIAL_PANIC_RESET", "not set"), cfg.get("CROWNLTE_PANIC_TEST", "not set")))
        rep(has_trial_str and has_pt_str, S, "marker or nonce in the DTB => trial Image: both "
            "'trial panic reset:' and 'panic-test:' strings (%s, %s)" %
            ("present" if has_trial_str else "absent", "present" if has_pt_str else "absent"))
    nonce = None
    if nonce_raw is not None:
        ok = len(nonce_raw) == 17 and nonce_raw[16:] == b"\0" and HEX16.fullmatch(nonce_raw[:16].decode("ascii", "replace"))
        nonce = nonce_raw[:16].decode("ascii", "replace") if ok else None
        rep(bool(ok), S, "/chosen crownlte,panic-test-nonce is 16 lowercase hex (%r)" % nonce_raw)
        rep(cfg.get("CROWNLTE_PANIC_TEST") == "y", S,
            "nonce in DTB => CONFIG_CROWNLTE_PANIC_TEST=y (%s)" % cfg.get("CROWNLTE_PANIC_TEST", "not set"))
        if not a.ledger_dir:
            rep(False, S, "nonce not reserved yet: --ledger-dir not given")
        elif not os.path.isdir(a.ledger_dir):
            rep(False, S, "nonce not reserved yet: --ledger-dir %s is not a directory" % a.ledger_dir)
        else:
            ents = os.listdir(a.ledger_dir)	# names only, nothing opened
            hit = [e for e in ents if nonce is not None and e.lower() == nonce]
            rep(nonce is not None and not hit, S, "nonce %s not reserved yet: no %s in %s "
                "(%d ledger entries)" % (nonce, "/".join(hit) or nonce, a.ledger_dir, len(ents)))
    else:
        rep(False, S, "trial DTB has /chosen crownlte,panic-test-nonce (every A10.2 run has a nonce): none")
    rep(has_trial_str == (cfg.get("CROWNLTE_TRIAL_PANIC_RESET") == "y"), S,
        "Image 'trial panic reset:' strings %s, as the config says" % ("present" if has_trial_str else "absent"))
    rep(has_pt_str == (cfg.get("CROWNLTE_PANIC_TEST") == "y"), S,
        "Image 'panic-test:' strings %s, as the config says" % ("present" if has_pt_str else "absent"))
    if a.pack:
        want_pr = "on" if marker_on else "off"
        rep(mget("panic_reset") == want_pr, S, "manifest panic_reset %r = marker %s" %
            (mget("panic_reset"), want_pr))
        # every trial pack carries a nonce: panic_test is "on" (A6 ruling)
        rep(mget("panic_test") == "on" and nonce_raw is not None, S,
            "manifest panic_test %r = on, and the DTB has the nonce (%s)" %
            (mget("panic_test"), "present" if nonce_raw is not None else "absent"))
        mv = mget("dtb_variant")
        rep(mv in VARIANTS and mv == dtb_variant, S, "manifest dtb_variant %r is %s and names the DTB's "
            "variant (%s)" % (mv, "|".join(sorted(VARIANTS)), dtb_variant or "none"))
        d = mget("daily_boot_sha256")
        rep(isinstance(d, str) and bool(HEX64.fullmatch(d)), S, "manifest daily_boot_sha256 is 64 lowercase hex (%r)" % (d,))
        # the harness reserves the manifest's nonce (A8.4): it is the DTB's
        mn = mget("panic_test_nonce")
        rep(nonce is not None and mn == nonce, S, "manifest panic_test_nonce %r is the DTB's nonce (%s)" %
            (mn, nonce or "no valid nonce"))
    else:
        rep(False, S, "manifest checks: no --pack given")
    # The step binding (impl review R7): the pack's shape is the one its
    # A10.2 step needs (STEPS), checked on the DTB itself and on the
    # manifest; --step is the step the harness is about to run.
    ms = mget("step")
    ms_ok = isinstance(ms, str) and ms in STEPS
    if a.pack:
        rep(ms_ok, S, "manifest step %r is an A10.2 step (%s)" % (ms, "|".join(STEPS)))
    # --step is required (impl review R8): without it a pack would be
    # validated only against the step its own manifest names
    if a.step is None:
        rep(False, S, "--step given (required for a trial pack: the step the harness is about to "
            "run; manifest step %r)" % (ms,))
    else:
        rep(a.step in STEPS, S, "--step %r is an A10.2 step (%s)" % (a.step, "|".join(STEPS)))
        rep(bool(a.pack) and a.step == ms, S, "--step %s equals the manifest step %r%s" %
            (a.step, ms, "" if a.pack else " (no --pack: no manifest step to bind)"))
    step = ms if ms_ok else a.step if a.step in STEPS else None
    if step is None:
        rep(False, S, "pack shape bound to an A10.2 step: no step (manifest %r, --step %r)" % (ms, a.step))
    else:
        wv, wp = STEPS[step]
        mk = "on" if marker_on else "off"
        rep(dtb_variant == wv, S, "step %s (%s) needs the %s DTB variant: the DTB is %s" %
            (step, "manifest" if ms_ok else "--step", wv, dtb_variant or "no A10 variant"))
        rep(mk == wp, S, "step %s needs the marker %s: the DTB's marker is %s" % (step, wp, mk))
        if a.pack:
            rep(mget("dtb_variant") == wv, S, "step %s needs manifest dtb_variant %s (%r)" %
                (step, wv, mget("dtb_variant")))
            rep(mget("panic_reset") == wp, S, "step %s needs manifest panic_reset %s (%r)" %
                (step, wp, mget("panic_reset")))
    # early_init_dt_scan_chosen(): the first bootargs, strscpy()'d into
    # COMMAND_LINE_SIZE; CONFIG_CMDLINE only when bootargs is empty
    # (CMDLINE_FROM_BOOTLOADER). FORCE and EXTEND change that and are not
    # modelled; nor is bootconfig. parse_args() stops at "--". cfg is the
    # config embedded in the checked Image (CFG above), not a config file.
    for o, why in (("CMDLINE_FORCE", "CONFIG_CMDLINE replaces the bootargs"),
                   ("CMDLINE_EXTEND", "CONFIG_CMDLINE is appended, not modelled"),
                   ("BOOT_CONFIG", "bootconfig can add kernel parameters, not modelled")):
        rep(cfg.get(o) != "y", S, "config: CONFIG_%s not =y (%s) (%s)" % (o, why, cfg.get(o, "not set")))
    ba = chosen.get("bootargs")
    ba = ba[:min(len(ba), COMMAND_LINE_SIZE) - 1].split(b"\0")[0].decode("ascii", "replace") if ba else ""
    c = cfg.get("CMDLINE", "")
    if len(c) >= 2 and c[0] == c[-1] == '"':	# a Kconfig string, escaped
        c = re.sub(r'\\(.)', r"\1", c[1:-1])
    eff = ba if ba else c
    toks = kernel_params(eff)
    rep(("no_console_suspend", None) in toks, S, "kernel command line (/chosen bootargs%s) has "
        "no_console_suspend before any \"--\"" % ("" if ba else ", empty: CONFIG_CMDLINE"))
    # any built-in command line counts too (conservative)
    toks += kernel_params(c)
    # parameq(): '-' and '_' are the same in parameter names; no ramoops.*
    # (a parameter instance probes before the DT node, or moves it),
    # pstore.* (backend selection) or reserve_mem= (named regions for
    # ramoops.mem_name) is in any validated pack
    rp = []
    for n, v in toks:
        k = n.replace("-", "_")
        if k.startswith("ramoops.") or k.startswith("pstore.") or k == "reserve_mem":
            rp.append(n if v is None else n + "=" + v)
    rep(not rp, S, "kernel command line (/chosen bootargs, CONFIG_CMDLINE) has no ramoops.*, "
        "pstore.* or reserve_mem= parameter (names compared as parameq() does)%s" %
        (" (" + " ".join(rp) + ")" if rp else ""))
    ro = [n for n in order if n.rsplit("/", 1)[-1] == "ramoops@fed10000"]
    rep(len(ro) == 1, S, "one ramoops@fed10000 node (%s)" % (", ".join(ro) or "none"))
    if len(ro) == 1:
        st = nodes[ro[0]].get("status")
        rep(available(ro[0]), S, "ramoops@fed10000 available (status %s)" %
            ("absent" if st is None else repr(st)))
        # fs/pstore/ram.c dt_match and of_platform's reserved_mem_matches
        # (which creates the device) both match "ramoops"
        rep(compatible(ro[0], "ramoops"), S, "ramoops@fed10000 compatible \"ramoops\" (%s)" %
            (", ".join(strlist(nodes[ro[0]].get("compatible"))) or "no compatible"))
        other = [n for n in order if n != ro[0] and available(n) and compatible(n, "ramoops")]
        rep(not other, S, "no other available node compatible \"ramoops\" (ramoops probes "
            "once)%s" % (" (" + ", ".join(other) + ")" if other else ""))
        # every property ramoops_parse_dt() reads equals the validated
        # node; anything else it reads (flags, mem-type, max-reason,
        # unbuffered, no-dump-oops) or any other property fails
        props = nodes[ro[0]]
        for p, want in RAMOOPS_R13:
            v = props.get(p)
            rep(v == want, S, "ramoops %s = %s, as in the validated r13 trial DTB (%s)" %
                (p, want.hex(), "absent" if v is None else v.hex()))
        extra = sorted(set(props) - set(p for p, _ in RAMOOPS_R13) - {"compatible", "status"})
        rep(not extra, S, "ramoops@fed10000 has no property besides compatible, status and %s%s" %
            (", ".join(p for p, _ in RAMOOPS_R13), " (" + ", ".join(extra) + ")" if extra else ""))
    for o in ("PSTORE_RAM", "PSTORE_CONSOLE"):
        rep(cfg.get(o) == "y", S, "config: CONFIG_%s=y" % o)
else:
    S = "S3"
    if a.step is not None:
        rep(False, S, "--step %r: a daily image is built for no A10.2 step" % a.step)
    rep("CROWNLTE_TRIAL_PANIC_RESET" in notset and "CROWNLTE_TRIAL_PANIC_RESET" not in cfg, S,
        "config: # CONFIG_CROWNLTE_TRIAL_PANIC_RESET is not set")
    # Kconfig writes no line for an option whose dependency is off
    rep("CROWNLTE_PANIC_TEST" not in cfg, S, "config: CONFIG_CROWNLTE_PANIC_TEST not set (%s)" %
        ("'is not set' line" if "CROWNLTE_PANIC_TEST" in notset else "no line: its dependency is off"))
    rep(not has_trial_str, S, "Image: no 'trial panic reset:' string")
    rep(not has_pt_str, S, "Image: no 'panic-test:' string")
    rep(not marker_props, S, "DTB: no %s property%s" %
        (MARKER, " (" + ", ".join(marker_props) + ")" if marker_props else ""))
    rep(not marker_nodes, S, "DTB: no node compatible %s" % MARKER)
    rep(not nonce_nodes, S, "DTB: no %s in any node%s" %
        (NONCE, " (" + ", ".join(nonce_nodes) + ")" if nonce_nodes else ""))
    tp = ["%s:%s" % (n, p) for n in order for p in nodes[n]
          if p.startswith("samsung,trial-") or p.startswith("crownlte,trial-")]
    rep(not tp, S, "DTB: no samsung,trial-* or crownlte,trial-* property%s" %
        (" (" + ", ".join(tp[:6]) + (" ..." if len(tp) > 6 else "") + ")" if tp else ""))

# ---- S4 -----------------------------------------------------------------
BOOT_PAGE = 2048
BOOT_PARTS = (("kernel", 8), ("ramdisk", 16), ("second", 24), ("dt", 40))
# pack-rom-ram.py copies the header and the ramdisk, second and dt parts of
# its parent RECOVERY image (acpm-q-parent-delayed-ufs-recovery.img, sha256
# a8198be0..., the manifests' parent_recovery_sha256), changes only
# kernel_size (bytes 8-11) and the id (576-607), and pads with zeros to the
# parent's length, 68149248 (the r13-r15 manifests' recovery_bytes).
PARENT_SHA256 = "a8198be0edb624a1a609538d4dab6e67ca47ca702dedf3e455e16ba5b009d8da"
PARTITION_BYTES = 68149248
PARENT_HDR = (("magic", 0, b"ANDROID!"),
              ("kernel_addr", 12, struct.pack("<I", 0x10008000)),
              ("ramdisk_size", 16, struct.pack("<I", 20)),
              ("ramdisk_addr", 20, struct.pack("<I", 0x11000000)),
              ("second_size", 24, struct.pack("<I", 0)),
              ("second_addr", 28, struct.pack("<I", 0)),
              ("tags_addr", 32, struct.pack("<I", 0x10000100)),
              ("page_size", 36, struct.pack("<I", BOOT_PAGE)),
              ("dt_size", 40, struct.pack("<I", 307200)),
              ("os_version", 44, struct.pack("<I", 0x200001a8)),
              ("name and cmdline", 48, bytes(576 - 48)),
              ("id tail and extra_cmdline", 596, bytes(BOOT_PAGE - 596)))
PARENT_PARTS = {"ramdisk": "9ceffb7310338057cfe71a4ae1e2c98d2c485d81cdef906532a801f457a38d64",
                "second": hashlib.sha256(b"").hexdigest(),
                "dt": "cc91a1a4648e4319ca4bbfedd388ee32311d6397d8c1bbdb20ed08f5c41c8e85"}

def boot_loader(d):
    """the kernel part (the shim loader that carries the Image, DTB and
    ramdisk) of a boot image laid out as pack-rom-ram.py writes it: the
    Samsung v0 header of the parent RECOVERY (page 2048, the word at 40 is
    dt_size), kernel/ramdisk/second/dt each from a page boundary and
    zero-padded to the next, SEANDROIDENFORCE, then zeros to the partition
    size; id = SHA-1 over each part and its u32 size (dt only if not
    empty) + 12 zero bytes. (bytes or None, text)"""
    if len(d) < BOOT_PAGE or d[:8] != b"ANDROID!":
        return None, "not an Android boot image (no ANDROID! magic or shorter than a header)"
    page = struct.unpack_from("<I", d, 36)[0]
    if page != BOOT_PAGE:
        return None, "page size %d, the packer writes %d" % (page, BOOT_PAGE)
    if 1 <= struct.unpack_from("<I", d, 40)[0] <= 4:
        return None, "AOSP header_version %d at 40, the packer writes the Samsung v0 " \
            "header (dt_size there)" % struct.unpack_from("<I", d, 40)[0]
    if len(d) % page:
        return None, "file size %d is not a multiple of the page %d" % (len(d), page)
    for name, off, want in PARENT_HDR:
        if d[off:off + len(want)] != want:
            return None, "header %s at %d is %s, the parent's (kept by the packer) is %s" % \
                (name, off, d[off:off + min(len(want), 16)].hex(), want[:16].hex())
    pos, parts, lay = page, {}, []
    for name, field in BOOT_PARTS:
        ln = struct.unpack_from("<I", d, field)[0]
        end = pos + (ln + page - 1) // page * page
        if end > len(d):
            return None, "%s part (%d bytes at %d) extends past the end of the file (%d bytes)" % \
                (name, ln, pos, len(d))
        if any(d[pos + ln:end]):
            return None, "%s part: padding to the page boundary not zero" % name
        parts[name] = d[pos:pos + ln]
        lay.append("%s %d@%d" % (name, ln, pos))
        pos = end
    if not parts["kernel"]:
        return None, "empty kernel part"
    for name, want in sorted(PARENT_PARTS.items()):
        if hashlib.sha256(parts[name]).hexdigest() != want:
            return None, "%s part sha256 %s, the parent's is %s" % \
                (name, hashlib.sha256(parts[name]).hexdigest()[:16], want[:16])
    if d[pos:pos + 16] != b"SEANDROIDENFORCE":
        return None, "no SEANDROIDENFORCE right after the parts (at %d)" % pos
    if any(d[pos + 16:]):
        return None, "data after SEANDROIDENFORCE (at %d) is not all zero" % (pos + 16)
    h = hashlib.sha1()
    for name, _ in BOOT_PARTS:
        if name != "dt" or parts["dt"]:
            h.update(parts[name])
            h.update(struct.pack("<I", len(parts[name])))
    if d[576:608] != h.digest() + bytes(12):
        return None, "header id %s is not the SHA-1 of the parts (%s)" % (d[576:596].hex(), h.hexdigest())
    if len(d) != PARTITION_BYTES:
        return None, "file size %d, the packer writes exactly the partition length %d" % \
            (len(d), PARTITION_BYTES)
    return parts["kernel"], "Samsung v0, page %d, %s, trailer at %d, zero to %d, id ok" % \
        (page, ", ".join(lay), pos, len(d))

# ---- the loader against the r15 build of shim bbea9590 --------------------
# The same shim build with other blobs differs only where the linker
# script moves things: the blobs themselves, the u64 words that hold an
# address (TEXT_BASE + offset, relocated region by region) or a blob or
# file length (kernel_size, ramdisk_size, the header's size), the
# ADRP + ADD/LDR immediates of the code's address references (each pair's
# target relocated), and the build-date string. Anything else, a changed
# instruction or opcode, a string, a table, a shifted layout, is another
# build and fails.
def align(v, n):
    return (v + n - 1) // n * n

def is_adrp(w):
    return (w & 0x9f000000) == 0x90000000

def adrp_off(w):
    imm = ((w >> 29) & 3) | (((w >> 5) & 0x7ffff) << 2)
    return (imm - (1 << 21) if imm & (1 << 20) else imm) << 12

def lo12(w):
    """ADD Xd, Xn, #imm12 or LDR/STR (unsigned offset): (Rn, Rd/Rt,
    byte offset, writes Rd/Rt, immediate-field mask), else None"""
    if (w & 0xffc00000) == 0x91000000:
        return (w >> 5) & 31, w & 31, (w >> 10) & 0xfff, True, 0xffc003ff
    if (w & 0x3b000000) == 0x39000000:
        size, v, opc = w >> 30, (w >> 26) & 1, (w >> 22) & 3
        scale = 4 if v and size == 0 and opc & 2 else size
        return (w >> 5) & 31, w & 31, ((w >> 10) & 0xfff) << scale, (not v) and opc != 0, 0xffc003ff
    return None

def ends_block(w, r):
    """a branch, or an instruction that (re)writes r: the ADRP's value ends"""
    if (w & 0x7c000000) == 0x14000000 or (w & 0xff000010) == 0x54000000 or \
            (w & 0x7c000000) == 0x34000000 or (w & 0xfe000000) == 0xd6000000:
        return True
    if (w >> 26) & 7 == 4 or (w >> 25) & 7 == 5:	# data processing: Rd
        return w & 31 == r
    if (w >> 25) & 5 == 4 and (w >> 22) & 1:	# a load: Rt (and Rt2)
        return w & 31 == r or ((w >> 27) & 7 == 5 and (w >> 10) & 31 == r)
    return False

def adrp_pairs(words):
    """(i, j): ADRP at word i, an ADD/LDR/STR at j whose base is its
    register, before a branch or a rewrite of that register (16 words)"""
    out = []
    for i, w in enumerate(words):
        if not is_adrp(w):
            continue
        r = w & 31
        for j in range(i + 1, min(i + 17, len(words))):
            x = words[j]
            u = lo12(x)
            if u and u[0] == r:
                out.append((i, j))
                if u[3] and u[1] == r:
                    break
                continue
            if (is_adrp(x) and x & 31 == r) or ends_block(x, r):
                break
    return out

def loader_vs_ref(L, R, image, dtb):
    """(failures, layout text, ramdisk slot) for the loader L against the
    r15 loader R"""
    T, DL = REF["text"], REF["data"]
    tail_r = REF["tail"]
    bad = []
    k0, k1 = T, T + len(image)
    d0 = align(k1, 4096)
    d1 = d0 + len(dtb)
    r0 = align(d1, 4096)
    if len(L) < r0 + DL + 8:
        return ["loader of %d bytes is too short for the Image, the DTB and the r15 data" % len(L)], "-", None
    # the length words of the reference (u64 outside the blobs)
    lens_ref = {REF["kernel"][1]: "kernel", REF["ramdisk"][1]: "ramdisk", REF["dtb"][1]: "dtb",
                REF["size"]: "size"}
    spans_r = ((0, T), (tail_r, tail_r + DL))
    len_pos = {}
    for lo, hi in spans_r:
        for p in range(lo, hi - 7, 8):
            v = struct.unpack_from("<Q", R, p)[0]
            if v in lens_ref:
                len_pos[p] = lens_ref[v]
    # .reloc_pad is BYTE(0) + ALIGN(16): the data starts 16 + DL or 8 + DL
    # before the end; take the one whose ramdisk_size word ends the ramdisk there
    cands = []
    for pad in (16, 8):
        tail = len(L) - DL - pad
        rdl = set(struct.unpack_from("<Q", L, tail + p - tail_r)[0] for p, k in len_pos.items()
                  if k == "ramdisk")
        if len(rdl) == 1:
            rl = rdl.pop()
            cands.append((align(r0 + rl, 8) != tail or (tail + DL) % 16 != 16 - pad, tail, rl, pad))
    if not cands:
        return ["no ramdisk_size word where the r15 loader has it"], "-", None
    _, tail, rl, pad = min(cands)
    r1 = r0 + rl
    lens_new = {"kernel": len(image), "ramdisk": rl, "dtb": len(dtb), "size": len(L)}
    for nm, s, e, blob in (("Image", k0, k1, image), ("DTB", d0, d1, dtb)):
        if L[s:e] != blob:
            bad.append("%s slot %d..%d does not hold the checked %s" % (nm, s, e, nm))
    for s, e in ((k1, d0), (d1, r0), (r1, tail), (tail + DL, len(L))):
        if s > e or any(L[s:e]):
            bad.append("gap %d..%d (alignment or .reloc_pad) not zero or negative" % (s, e))
    if align(r1, 8) != tail:
        bad.append("ramdisk end %d + ALIGN(8) is not the data start %d" % (r1, tail))
    stack_n = align(len(L) + REF["bss"], 4096)
    blobs = ((REF["kernel"], (k0, len(image))), (REF["dtb"], (d0, len(dtb))), (REF["ramdisk"], (r0, rl)))
    def remap(off):
        """the new offset of r15 loader offset off (text, blobs, data,
        .bss from the file end, .stack ALIGN(4096) after .bss)"""
        if 0 <= off < T:
            return off
        for (rs, rl_), (ns, nl) in blobs:
            if rs <= off <= rs + rl_:
                if off == rs + rl_:
                    return ns + nl
                return ns + off - rs if off - rs < nl else None
        if tail_r <= off <= tail_r + DL:
            return tail + off - tail_r
        if REF["size"] <= off <= REF["size"] + REF["bss"]:
            return len(L) + off - REF["size"]
        if REF["stack"] <= off <= REF["stack"] + 4096:
            return stack_n + off - REF["stack"]
        return None
    expl = set()
    naddr = nlen = 0
    for (lo, hi), shift in ((spans_r[0], 0), (spans_r[1], tail - tail_r)):
        for p in range(lo, hi - 7, 8):
            v = struct.unpack_from("<Q", R, p)[0]
            w = struct.unpack_from("<Q", L, p + shift)[0]
            if p in len_pos:
                want, kind = lens_new[len_pos[p]], "%s length" % len_pos[p]
                nlen += 1
            elif TEXT_BASE <= v < TEXT_BASE + 0x8000000:
                m = remap(v - TEXT_BASE)
                want, kind = None if m is None else TEXT_BASE + m, "address %#x" % v
                naddr += v != w
            else:
                continue
            if w == want:
                expl.update(range(p + shift, p + shift + 8))
            else:
                bad.append("u64 at %d (%s in r15) is %#x, the relocated value is %s" %
                           (p + shift, kind, w, "unmappable" if want is None else "%#x" % want))
    # the build date (lib/console banner "... - date YYYY-MM-DD HH:MM:SS")
    ndate = 0
    m = re.search(rb"date (\d{4}-\d\d-\d\d \d\d:\d\d:\d\d)\0", R[tail_r:tail_r + DL])
    if m:
        s = tail + m.start(1)
        if re.fullmatch(rb"\d{4}-\d\d-\d\d \d\d:\d\d:\d\d", L[s:s + 19]):
            expl.update(range(s, s + 19))
            ndate = 1
    rw = struct.unpack("<%dI" % (T // 4), R[:T])
    lw = struct.unpack("<%dI" % (T // 4), L[:T])
    npair = 0
    for i, j in adrp_pairs(rw):
        u, v = lo12(rw[j]), lo12(lw[j])
        if (lw[i] & 0x9f00001f) != (rw[i] & 0x9f00001f) or v is None or (lw[j] & u[4]) != (rw[j] & u[4]):
            bad.append("ADRP pair at %d/%d: not the r15 instructions with other immediates" % (i * 4, j * 4))
            continue
        tr = ((i * 4) & ~0xfff) + adrp_off(rw[i]) + u[2]
        tn = ((i * 4) & ~0xfff) + adrp_off(lw[i]) + v[2]
        want = remap(tr)
        if (lw[i], lw[j]) == (rw[i], rw[j]) and want is None:
            continue			# unchanged, target in no mapped region
        if tn != want:
            bad.append("ADRP pair at %d/%d targets %d, r15's target %d relocates to %s" %
                       (i * 4, j * 4, tn, tr, want))
        elif (lw[i], lw[j]) != (rw[i], rw[j]):
            npair += 1
            expl.update(range(i * 4, i * 4 + 4))
            expl.update(range(j * 4, j * 4 + 4))
    diff = [p for p in range(T) if L[p] != R[p] and p not in expl]
    diff += [tail + p for p in range(DL) if L[tail + p] != R[tail_r + p] and tail + p not in expl]
    for p in diff[:8]:
        if p < T:
            w = p // 4 * 4
            bad.append("text byte %d is %02x, r15 %02x (word %08x, r15 %08x)" %
                       (p, L[p], R[p], struct.unpack_from("<I", L, w)[0], struct.unpack_from("<I", R, w)[0]))
        else:
            bad.append("data byte +%d is %02x, r15 %02x" % (p - tail, L[p], R[p - tail + tail_r]))
    if len(diff) > 8:
        bad.append("... %d differing bytes outside the blobs not explained" % len(diff))
    return bad, "Image %d@%d, DTB %d@%d, ramdisk %d@%d, data %d@%d, .reloc_pad %d; changed and " \
        "relocated: %d address words, %d ADRP pairs, %d date string; %d length words" % \
        (len(image), k0, len(dtb), d0, rl, r0, DL, tail, pad, naddr, npair, ndate, nlen), L[r0:r1]

if a.pack and pack_kind["."] != "directory":
    rep(False, "S4", "--pack %s is a real directory (%s): nothing in it read" % (a.pack, pack_kind["."]))
elif a.pack:
    S = "S4"
    kind = lkind
    required = {"recovery.img": "regular file", "manifest.json": "regular file"}
    optional = {"loader-build.log": "regular file", "shim-out": "directory",
                "shim-src": "directory"} if a.allow_build_dirs else {}
    try:
        top = sorted(os.listdir(a.pack))
    except OSError as e:
        die(str(e))
    extra = [x for x in top if x not in required and x not in optional]
    rep(not extra, S, "pack holds only %s%s" % (", ".join(sorted(list(required) + list(optional))),
        " (extra: " + ", ".join(extra) + ")" if extra else ""))
    for x, want in sorted(required.items()):
        k = kind(os.path.join(a.pack, x))
        rep(k == want, S, "pack has %s as a %s (%s)" % (x, want, k))
    for x, want in sorted(optional.items()):
        k = kind(os.path.join(a.pack, x))
        if k != "missing":
            rep(k == want, S, "build output %s is a %s (%s)" % (x, want, k))
    real_pack = os.path.realpath(a.pack)
    forb, links_out, special = [], [], []
    for root, dirs, fs in os.walk(a.pack):	# does not follow symlinks
        for x in fs + dirs:
            p = os.path.join(root, x)
            rel = os.path.relpath(p, a.pack)
            if x.endswith(".tar") or x.endswith(".tar.md5") or x == "boot.img":
                forb.append(rel)
            k = kind(p)
            if k == "symlink":
                t = os.path.realpath(p)
                if os.path.commonpath([real_pack, t]) != real_pack:
                    links_out.append("%s -> %s" % (rel, os.readlink(p)))
            elif k == "special file":
                special.append(rel)
    rep(not forb, S, "no .tar, .tar.md5 or boot.img in the pack%s" % (" (" + ", ".join(forb) + ")" if forb else ""))
    rep(not links_out, S, "no symlink in the pack points outside it%s" %
        (" (" + ", ".join(links_out[:6]) + ")" if links_out else ""))
    rep(not special, S, "no special file in the pack%s" % (" (" + ", ".join(special[:6]) + ")" if special else ""))
    rep(isinstance(manifest, dict), S, "manifest.json is a JSON object%s" %
        ("" if isinstance(manifest, dict) else " (%s)" % manifest))
    rimg = os.path.join(a.pack, "recovery.img")
    rh, loader, ltxt = None, None, "recovery.img is a %s: not read" % pack_kind["recovery.img"]
    if pack_kind["recovery.img"] == "regular file" and kind(rimg) == "regular file":
        try:
            with open(rimg, "rb") as f:
                rd = f.read()
        except OSError as e:
            die(str(e))
        rh = hashlib.sha256(rd).hexdigest()
        loader, ltxt = boot_loader(rd)
        del rd
    rep(loader is not None, S, "recovery.img is an Android boot image laid out as the packer writes it (%s)" % ltxt)
    for nm, blob in (("Image", image), ("DTB", dtb)):
        at = loader.find(blob) if loader is not None else -1
        again = loader.find(blob, at + 1) if at >= 0 else -1
        rep(at >= 0 and again < 0, S, "recovery.img loader carries the checked %s exactly once (%s)" %
            (nm, "not checked: no valid boot image" if loader is None else
             "not found" if at < 0 else "at %d" % at if again < 0 else "at %d and %d" % (at, again)))
    rep(mget("shim_commit") == SHIM_COMMIT, S, "manifest shim_commit is %s, the shim with the "
        "force-reset bounce to BOOT (%r)" % (SHIM_COMMIT[:12], mget("shim_commit")))
    rk = lkind(a.ref_recovery)
    ref_loader = None
    if rk != "regular file":
        rep(False, S, "reference r15 recovery.img --ref-recovery %s is a regular file (%s)" % (a.ref_recovery, rk))
    else:
        try:
            with open(a.ref_recovery, "rb") as f:
                rr = f.read()
        except OSError as e:
            die(str(e))
        rrh = hashlib.sha256(rr).hexdigest()
        rep(rrh == REF_RECOVERY_SHA256, S, "reference %s is the validated r15 recovery.img %s (%s)" %
            (a.ref_recovery, REF_RECOVERY_SHA256[:16], rrh[:16]))
        if rrh == REF_RECOVERY_SHA256:
            ref_loader = boot_loader(rr)[0]
        del rr
    rep(mget("ramdisk_sha256") == RAMDISK_SHA256, S, "manifest ramdisk_sha256 is the validated trial "
        "ramdisk %s (%r)" % (RAMDISK_SHA256[:16], mget("ramdisk_sha256")))
    if loader is None or ref_loader is None:
        why = "no valid boot image" if loader is None else "no reference"
        rep(False, S, "recovery.img loader is the shim %s build (r15's loader relocated to these blobs): "
            "not checked (%s)" % (SHIM_COMMIT[:12], why))
        rep(False, S, "the loader's ramdisk slot is the validated trial ramdisk %s: not checked (%s)" %
            (RAMDISK_SHA256[:16], why))
    else:
        bad, lay, rdslot = loader_vs_ref(loader, ref_loader, image, dtb)
        for x in bad:
            rep(False, S, "loader not the r15 shim build: " + x)
        rep(not bad, S, "recovery.img loader is the shim %s build: the r15 loader with only the blobs, "
            "their relocations and the date changed (%s)" % (SHIM_COMMIT[:12], lay))
        rh_ = hashlib.sha256(rdslot).hexdigest() if rdslot is not None else None
        rep(rh_ == RAMDISK_SHA256, S, "the loader's ramdisk slot is the validated trial ramdisk %s "
            "(%s bytes, sha256 %s)" % (RAMDISK_SHA256[:16], len(rdslot) if rdslot is not None else "no",
                                       rh_))
        rep(rh_ is not None and mget("ramdisk_sha256") == rh_, S, "manifest ramdisk_sha256 %r = the loader's "
            "ramdisk slot (%s)" % (mget("ramdisk_sha256"), rh_))
    ms = mget("recovery_sha256")
    rep(rh is not None and ms == rh, S, "manifest recovery_sha256 %s = sha256(recovery.img) %s" % (ms, rh))
    exp = a.expect_recovery_sha256
    rep(exp is not None and ms == exp, S, "manifest recovery_sha256 = expected hash for run-trial.sh (%s)" % exp)
    rep(mget("parent_recovery_sha256") == PARENT_SHA256, S, "manifest parent_recovery_sha256 is the "
        "validated parent %s (%r)" % (PARENT_SHA256[:16], mget("parent_recovery_sha256")))
    rep(mget("recovery_bytes") == PARTITION_BYTES, S, "manifest recovery_bytes is the partition "
        "length %d (%r)" % (PARTITION_BYTES, mget("recovery_bytes")))
    rep(isinstance(mget("daily_boot_sha256"), str) and bool(HEX64.fullmatch(mget("daily_boot_sha256") or "")), S,
        "manifest carries daily_boot_sha256 (run-trial.sh refuses a pack without it)")
    ih, dh = hashlib.sha256(image).hexdigest(), hashlib.sha256(dtb).hexdigest()
    rep(mget("Image_sha256") == ih, S, "manifest Image_sha256 = the checked Image (%s)" % ih[:16])
    rep(mget("dtb_sha256") == dh, S, "manifest dtb_sha256 = the checked DTB (%s)" % dh[:16])
    rep(mget("kernel_commit") == rev, S, "manifest kernel_commit %r = --commit %s (the Image banner's "
        "source, SRC)" % (mget("kernel_commit"), rev))

nf = results.count(False)
print("RESULT %s: %s, %d checks, %d failed" % ("PASS" if not nf else "FAIL", a.mode, len(results), nf))
sys.exit(1 if nf else 0)
PY
