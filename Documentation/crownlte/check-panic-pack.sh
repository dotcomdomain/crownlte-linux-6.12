#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# check-panic-pack.sh: packaging assertions of the crownlte panic-restart
# series (design r8, A6 S1-S3 and the pack-output/manifest part of S4).
# Read-only; fails the pack build on any failed assertion.
#
#   check-panic-pack.sh --mode trial|daily --config .config --image Image
#       --dtb file.dtb --src <kernel git tree> [--commit REV]
#       [--vmlinux <build>/vmlinux] [--waive PATH:NOTIFIER]...
#       [--ledger-dir DIR]
#       [--pack DIR --expect-recovery-sha256 HEX [--allow-build-dirs]]
#
# Inputs (--config, --image, --dtb, --vmlinux) must be regular files; the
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
# S2 (trial): any samsung,trial-panic-reset property => CONFIG_CROWNLTE_
#    TRIAL_PANIC_RESET=y; the property only on the selected, available
#    diagnostic node, empty, never as a node compatible; reg as above when
#    set; crownlte,panic-test-nonce only in /chosen; a nonce =>
#    CONFIG_CROWNLTE_PANIC_TEST=y, 16 lowercase hex, not reserved yet:
#    --ledger-dir (a copy of the PC ledger panic-test-ledger, one file per
#    reserved nonce, A8.4) is required and must not hold <nonce>; a pack
#    with the marker or a nonce has both options =y and both "trial panic
#    reset:" and "panic-test:" strings in its Image; manifest panic_reset
#    on|off and panic_test <nonce>|off equal the DTB; the Image strings
#    agree with the config; no_console_suspend in bootargs; one
#    ramoops@fed10000, available (no status, or "okay"/"ok"), compatible
#    "ramoops" (what fs/pstore/ram.c and of_platform's reserved-memory
#    list match, strcasecmp on any entry), the only available node with
#    that compatible (ramoops probes once), reg, record-size, console-size,
#    pmsg-size, ftrace-size and ecc-size exactly as in the validated r13
#    trial DTB and no other property but compatible and status; no
#    ramoops.*, pstore.* or reserve_mem= parameter in bootargs or
#    CONFIG_CMDLINE (split as next_arg() does, '-' = '_' in names);
#    PSTORE_RAM=y, PSTORE_CONSOLE=y; daily_boot_sha256 64 hex.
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
#    dtb_sha256 equal the given Image and DTB; recovery.img is an Android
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
#    DTB, each exactly once (as the verify-su-r*.py scripts locate them).
#
# Prints one PASS/FAIL/INFO/WAIVED line per assertion and a RESULT line.
# Exit 0: all pass. 1: an assertion failed. 2: usage or input error.
exec python3 -I - "$@" <<'PY'
import argparse, hashlib, json, os, re, stat, struct, subprocess, sys

ap = argparse.ArgumentParser(prog="check-panic-pack.sh")
ap.add_argument("--mode", choices=("trial", "daily"), required=True)
ap.add_argument("--config", required=True)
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
    cfg_lines = open(a.config).read().splitlines()
    image = open(a.image, "rb").read()
    dtb = open(a.dtb, "rb").read()
except OSError as e:
    die(str(e))
cfg, notset = {}, set()
for l in cfg_lines:
    m = re.match(r"CONFIG_(\w+)=(.*)$", l)
    if m:
        cfg[m.group(1)] = m.group(2)
    m = re.match(r"# CONFIG_(\w+) is not set$", l)
    if m:
        notset.add(m.group(1))

def parse_fdt(d):
    if len(d) < 40 or struct.unpack(">I", d[:4])[0] != 0xd00dfeed:
        die("%s: not a flattened device tree" % a.dtb)
    (_, total, off_st, off_str, _, ver, _, _, sz_str, sz_st) = struct.unpack(">10I", d[:40])
    if total > len(d):
        die("%s: truncated" % a.dtb)
    nodes, order, stack, p = {}, [], [], off_st
    def cstr(o):
        return d[o:d.index(b"\0", o)].decode("ascii", "replace")
    while True:
        tag = struct.unpack(">I", d[p:p + 4])[0]
        p += 4
        if tag == 1:
            name = cstr(p)
            p = (p + len(name) + 1 + 3) & ~3
            path = "/" if not stack else (stack[-1].rstrip("/") + "/" + name)
            if path in nodes:
                die("%s: duplicate node %s" % (a.dtb, path))
            stack.append(path)
            nodes[path] = {}
            order.append(path)		# pre-order = the kernel's allnodes order
        elif tag == 2:
            stack.pop()
        elif tag == 3:
            ln, no = struct.unpack(">II", d[p:p + 8])
            p += 8
            nodes[stack[-1]][cstr(off_str + no)] = d[p:p + ln]
            p = (p + ln + 3) & ~3
        elif tag == 4:
            pass
        elif tag == 9:
            break
        else:
            die("%s: bad FDT tag %#x" % (a.dtb, tag))
    return nodes, order

nodes, order = parse_fdt(dtb)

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
if a.mode == "trial":
    S = "S2"
    rep(not marker_props or cfg.get("CROWNLTE_TRIAL_PANIC_RESET") == "y", S,
        "%s in DTB (%s) => CONFIG_CROWNLTE_TRIAL_PANIC_RESET=y (%s)" %
        (MARKER, ", ".join(marker_props) or "none", cfg.get("CROWNLTE_TRIAL_PANIC_RESET", "not set")))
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
        rep(None, S, "no /chosen crownlte,panic-test-nonce")
    rep(has_trial_str == (cfg.get("CROWNLTE_TRIAL_PANIC_RESET") == "y"), S,
        "Image 'trial panic reset:' strings %s, as the config says" % ("present" if has_trial_str else "absent"))
    rep(has_pt_str == (cfg.get("CROWNLTE_PANIC_TEST") == "y"), S,
        "Image 'panic-test:' strings %s, as the config says" % ("present" if has_pt_str else "absent"))
    if a.pack:
        want_pr = "on" if marker_on else "off"
        rep(mget("panic_reset") == want_pr, S, "manifest panic_reset %r = marker %s" %
            (mget("panic_reset"), want_pr))
        want_pt = nonce if nonce_raw is not None else "off"
        rep(mget("panic_test") == want_pt and want_pt is not None, S,
            "manifest panic_test %r = DTB nonce %r" % (mget("panic_test"), want_pt))
        d = mget("daily_boot_sha256")
        rep(isinstance(d, str) and bool(HEX64.fullmatch(d)), S, "manifest daily_boot_sha256 is 64 lowercase hex (%r)" % (d,))
    else:
        rep(False, S, "manifest checks: no --pack given")
    args_ = strlist(chosen.get("bootargs"))
    toks = kernel_params(args_[0]) if args_ else []
    rep(("no_console_suspend", None) in toks, S, "/chosen bootargs has no_console_suspend")
    # the built-in command line is parsed with the bootargs
    c = cfg.get("CMDLINE", "")
    if len(c) >= 2 and c[0] == c[-1] == '"':	# a Kconfig string, escaped
        c = re.sub(r'\\(.)', r"\1", c[1:-1])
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

nf = results.count(False)
print("RESULT %s: %s, %d checks, %d failed" % ("PASS" if not nf else "FAIL", a.mode, len(results), nf))
sys.exit(1 if nf else 0)
PY
