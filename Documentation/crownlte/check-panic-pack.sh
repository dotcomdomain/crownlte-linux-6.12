#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# check-panic-pack.sh: packaging assertions of the crownlte panic-restart
# series (design r8, A6 S1-S3 and the pack-output/manifest part of S4).
# Read-only; fails the pack build on any failed assertion.
#
#   check-panic-pack.sh --mode trial|daily --config .config --image Image
#       --dtb file.dtb --src <kernel git tree> [--commit REV]
#       [--objects <build>/vmlinux.a] [--waive PATH:NOTIFIER]...
#       [--ledger-dir DIR]
#       [--pack DIR --expect-recovery-sha256 HEX [--allow-build-dirs]]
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
#    whitespace). --objects limits this to objects in that archive only
#    when the archive is shown to belong to the Image: the vmlinux beside it
#    has a GNU build-id note that the Image contains, and the archive is not
#    newer than that vmlinux. Otherwise S1 FAILs and all sources are
#    scanned. The DT-only mmc-pwrseq-emmc handler counts only if the DTB has
#    that node; --waive accepts a reviewed handler and prints it. The DTB's
#    /psci compatible is printed and must equal the manifest's.
# S2 (trial): any samsung,trial-panic-reset property => CONFIG_CROWNLTE_
#    TRIAL_PANIC_RESET=y; the property only on the selected, available
#    diagnostic node, empty, never as a node compatible; reg as above when
#    set; /chosen crownlte,panic-test-nonce => CONFIG_CROWNLTE_PANIC_TEST=y,
#    16 lowercase hex, not reserved yet: --ledger-dir (a copy of the PC
#    ledger panic-test-ledger, one file per reserved nonce, A8.4) is
#    required and must not hold <nonce>; manifest panic_reset on|off and
#    panic_test <nonce>|off equal the DTB; the Image strings agree with the
#    config; no_console_suspend in bootargs; ramoops@fed10000 reg size
#    0x8000, console-size 0x4000; PSTORE_RAM=y, PSTORE_CONSOLE=y;
#    daily_boot_sha256 64 hex.
# S3 (daily): both options not set (TRIAL_PANIC_RESET as an "is not set"
#    line; PANIC_TEST has no line when its dependency is off); the Image has
#    neither "trial panic reset:" nor "panic-test:"; the DTB has no
#    samsung,trial-panic-reset (property or compatible), no nonce and no
#    samsung,trial-* or crownlte,trial-* property.
# S4 (--pack): the pack holds recovery.img and manifest.json only, both
#    regular files (not symlinks); with --allow-build-dirs also exactly
#    loader-build.log (regular file), shim-out/ and shim-src/ (real
#    directories); nothing in the pack is a symlink pointing outside it, a
#    special file, a .tar, .tar.md5 or boot.img; recovery_sha256 =
#    sha256(recovery.img) = --expect-recovery-sha256; Image_sha256 and
#    dtb_sha256 equal the given Image and DTB.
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
ap.add_argument("--objects")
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

def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()

HEX64 = re.compile(r"[0-9a-f]{64}")
HEX16 = re.compile(r"[0-9a-f]{16}")
DIAG_COMPAT = "samsung,exynos9810-crownlte-diagnostic-restart"
MARKER = "samsung,trial-panic-reset"

# ---- inputs -------------------------------------------------------------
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
nonce_raw = chosen.get("crownlte,panic-test-nonce")
psci = strlist(nodes.get("/psci", {}).get("compatible"))

manifest = None
if a.pack:
    mpath = os.path.join(a.pack, "manifest.json")
    if os.path.islink(mpath):
        manifest = ValueError("manifest.json is a symlink: not read")
    else:
        try:
            manifest = json.load(open(mpath))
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

def archive_members(path):
    """member names of a GNU (thin or regular) archive, as stored"""
    try:
        d = open(path, "rb").read()
    except OSError as e:
        die(str(e))
    thin = d[:8] == b"!<thin>\n"
    if not thin and d[:8] != b"!<arch>\n":
        die("%s: not an ar archive" % path)
    p, names, table = 8, [], b""
    while p + 60 <= len(d):
        h = d[p:p + 60]
        if h[58:60] != b"`\n":
            die("%s: bad member header at %d" % (path, p))
        name, size = h[:16].rstrip(b" "), int(h[48:58])
        p += 60
        if name in (b"/", b"/SYM64/"):
            p += size + (size & 1)
            continue
        if name == b"//":
            table = d[p:p + size]
            p += size + (size & 1)
            continue
        if name.startswith(b"/") and name[1:].isdigit():
            o = int(name[1:])
            n = table[o:table.index(b"/\n", o)]
        else:
            n = name[:-1] if name.endswith(b"/") else name
        names.append(n.decode("utf-8", "replace"))
        if not thin:
            p += size + (size & 1)
    return names

def elf_build_id_note(path):
    """the whole GNU build-id note (header, name, desc) of a 64-bit LE ELF"""
    try:
        d = open(path, "rb").read()
    except OSError:
        return None
    if d[:4] != b"\x7fELF" or d[4] != 2 or d[5] != 1:
        return None
    shoff = struct.unpack_from("<Q", d, 0x28)[0]
    shentsize, shnum = struct.unpack_from("<HH", d, 0x3a)
    for i in range(shnum):
        sh = struct.unpack_from("<IIQQQQIIQQ", d, shoff + i * shentsize)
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

linked = None
if a.objects:
    vml = os.path.join(os.path.dirname(os.path.abspath(a.objects)), "vmlinux")
    note = elf_build_id_note(vml)
    why = None
    if not os.path.isfile(a.objects):
        why = "%s missing" % a.objects
    elif note is None:
        why = "no vmlinux with a GNU build-id beside the archive (%s)" % vml
    elif note not in image:
        why = "the Image does not contain build-id %s of %s" % (note[-20:].hex(), vml)
    elif os.stat(a.objects).st_mtime > os.stat(vml).st_mtime:
        why = "the archive is newer than %s" % vml
    if why:
        rep(False, S, "--objects %s belongs to the checked Image: %s; filter not used, "
            "scanning all sources" % (a.objects, why))
    else:
        rep(True, S, "--objects %s belongs to the checked Image (build-id %s of the vmlinux "
            "beside it is in the Image; archive not newer)" % (a.objects, note[-20:].hex()))
        linked = set(archive_members(a.objects))

def is_linked(f):
    return linked is None or f[:-2] + ".o" in linked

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

def watchdog_prio():
    """watchdog_core: the highest watchdog_set_restart_priority() in linked code"""
    vals = []
    for f in grep_files(r"watchdog_set_restart_priority"):
        if f == "drivers/watchdog/watchdog_core.c" or not is_linked(f):
            continue
        text = git("show", "%s:%s" % (rev, f))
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
for f in files:
    if f == "kernel/reboot.c" or not f.endswith(".c"):
        continue			# the API itself
    if not is_linked(f):
        continue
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
        if fn == "register_sys_off_handler":
            if re.sub(r"\s", "", args[0]) != "SYS_OFF_MODE_RESTART":
                continue
            exprs, label = [args[1] if len(args) > 1 else ""], args[1] if len(args) > 1 else "?"
        elif fn == "register_prioritized_restart_handler":
            exprs, label = [args[0]], args[0]
        elif devm:			# devm_register_restart_handler(): default
            exprs, label = ["SYS_OFF_PRIO_DEFAULT"], "default"
        else:
            if (f, re.sub(r"\s", "", args[0])) == GUARD:
                rep(None, S, "restart handler %s %s: the diagnostic guard (255)" % (where, args[0]))
                continue
            exprs, label = nb_priority(text, args[0]), args[0]
            if f == "drivers/watchdog/watchdog_core.c":
                v, why = watchdog_prio()
                exprs = [str(v)] if v is not None else []
                label = "%s (%s)" % (args[0], why)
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
rep(bad == 0, S, "no restart handler at priority >= 255 other than the guard%s" %
    (" (all sources)" if linked is None else " (linked objects only)"))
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
            ents = os.listdir(a.ledger_dir)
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
    rep("no_console_suspend" in (args_[0].split() if args_ else []), S,
        "/chosen bootargs has no_console_suspend")
    ro = [n for n in order if n.rsplit("/", 1)[-1] == "ramoops@fed10000"]
    rep(len(ro) == 1, S, "one ramoops@fed10000 node (%s)" % (", ".join(ro) or "none"))
    if len(ro) == 1:
        r = reg0(ro[0])
        cs = nodes[ro[0]].get("console-size")
        rep(r is not None and r[1] == 0x8000, S, "ramoops reg size 0x8000 (%s)" % ("%#x" % r[1] if r else "unreadable"))
        rep(cs is not None and len(cs) == 4 and struct.unpack(">I", cs)[0] == 0x4000, S,
            "ramoops console-size 0x4000 (%s)" % (cs.hex() if cs else "absent"))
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
    rep(nonce_raw is None, S, "DTB: no /chosen crownlte,panic-test-nonce")
    tp = ["%s:%s" % (n, p) for n in order for p in nodes[n]
          if p.startswith("samsung,trial-") or p.startswith("crownlte,trial-")]
    rep(not tp, S, "DTB: no samsung,trial-* or crownlte,trial-* property%s" %
        (" (" + ", ".join(tp[:6]) + (" ..." if len(tp) > 6 else "") + ")" if tp else ""))

# ---- S4 -----------------------------------------------------------------
if a.pack:
    S = "S4"
    def lmode(p):
        try:
            return os.lstat(p).st_mode
        except OSError:
            return None
    def kind(p):
        m = lmode(p)
        if m is None:
            return "missing"
        return ("regular file" if stat.S_ISREG(m) else "directory" if stat.S_ISDIR(m)
                else "symlink" if stat.S_ISLNK(m) else "special file")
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
    rh = sha256(rimg) if kind(rimg) == "regular file" else None
    ms = mget("recovery_sha256")
    rep(rh is not None and ms == rh, S, "manifest recovery_sha256 %s = sha256(recovery.img) %s" % (ms, rh))
    exp = a.expect_recovery_sha256
    rep(exp is not None and ms == exp, S, "manifest recovery_sha256 = expected hash for run-trial.sh (%s)" % exp)
    rep(isinstance(mget("daily_boot_sha256"), str) and bool(HEX64.fullmatch(mget("daily_boot_sha256") or "")), S,
        "manifest carries daily_boot_sha256 (run-trial.sh refuses a pack without it)")
    ih, dh = hashlib.sha256(image).hexdigest(), hashlib.sha256(dtb).hexdigest()
    rep(mget("Image_sha256") == ih, S, "manifest Image_sha256 = the checked Image (%s)" % ih[:16])
    rep(mget("dtb_sha256") == dh, S, "manifest dtb_sha256 = the checked DTB (%s)" % dh[:16])

nf = results.count(False)
print("RESULT %s: %s, %d checks, %d failed" % ("PASS" if not nf else "FAIL", a.mode, len(results), nf))
sys.exit(1 if nf else 0)
PY
