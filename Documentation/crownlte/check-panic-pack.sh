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
#       [--pack DIR --expect-recovery-sha256 HEX [--allow-build-dirs]]
#
# S1 (both modes): config has no modules, no syscon reboot/reboot-mode, no
#    kexec/crash dump, EFI, KGDB or pseudo-NMI, PM_AUTOSLEEP not set; the
#    Image has no "syscon-reboot" string; no restart handler at priority
#    >= 255 other than the diagnostic guard in the sources at REV (only
#    objects linked into vmlinux when --objects is given; the DT-only
#    mmc-pwrseq-emmc handler counts only if the DTB has that node; --waive
#    accepts a reviewed handler and prints it); the DTB's /psci compatible
#    is printed and must equal the manifest's psci_compatible.
# S2 (trial): marker node compatible "samsung,trial-panic-reset" =>
#    CONFIG_CROWNLTE_TRIAL_PANIC_RESET=y (and reg 0x14060000/0x4000);
#    /chosen crownlte,panic-test-nonce => CONFIG_CROWNLTE_PANIC_TEST=y, 16
#    lowercase hex; manifest panic_reset on|off and panic_test <nonce>|off
#    equal the DTB; the Image strings agree with the config; no_console_
#    suspend in bootargs; ramoops@fed10000 reg size 0x8000, console-size
#    0x4000; PSTORE_RAM=y, PSTORE_CONSOLE=y; daily_boot_sha256 64 hex.
# S3 (daily): both options not set (TRIAL_PANIC_RESET as an "is not set"
#    line; PANIC_TEST has no line when its dependency is off); the Image has neither "trial panic
#    reset:" nor "panic-test:"; the DTB has no trial marker, no nonce and no
#    samsung,trial-* or crownlte,trial-* property.
# S4 (--pack): the pack holds recovery.img and manifest.json only (with
#    --allow-build-dirs also the packer's loader-build.log, shim-out/ and
#    shim-src/); no .tar, .tar.md5 or boot.img anywhere in it;
#    recovery_sha256 = sha256(recovery.img) = --expect-recovery-sha256;
#    Image_sha256 and dtb_sha256 equal the given Image and DTB.
#
# Prints one PASS/FAIL/INFO/WAIVED line per assertion and a RESULT line.
# Exit 0: all pass. 1: an assertion failed. 2: usage or input error.
exec python3 -I - "$@" <<'PY'
import argparse, hashlib, json, os, re, struct, subprocess, sys

ap = argparse.ArgumentParser(prog="check-panic-pack.sh")
ap.add_argument("--mode", choices=("trial", "daily"), required=True)
ap.add_argument("--config", required=True)
ap.add_argument("--image", required=True)
ap.add_argument("--dtb", required=True)
ap.add_argument("--src", required=True)
ap.add_argument("--commit", default="HEAD")
ap.add_argument("--objects")
ap.add_argument("--waive", action="append", default=[])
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
            stack.append(path)
            nodes[path] = {}
            order.append(path)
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
    st = nodes[path].get("status")
    return st is None or strlist(st)[:1] in (["okay"], ["ok"])

def cells(path, name, default):
    v = nodes.get(path, {}).get(name)
    return struct.unpack(">I", v)[0] if v and len(v) == 4 else default

def parent(path):
    return "/" if path.count("/") == 1 else path.rsplit("/", 1)[0]

def reg0(path):
    """first (address, size) of reg, using the parent's cell counts"""
    par = parent(path)
    ac, sc = cells(par, "#address-cells", 2), cells(par, "#size-cells", 1)
    v = nodes[path].get("reg", b"")
    if len(v) < 4 * (ac + sc):
        return None
    w = struct.unpack(">%dI" % (ac + sc), v[:4 * (ac + sc)])
    addr = sum(x << (32 * (ac - 1 - i)) for i, x in enumerate(w[:ac]))
    size = sum(x << (32 * (sc - 1 - i)) for i, x in enumerate(w[ac:]))
    return addr, size

marker_nodes = [n for n in order
                if "samsung,trial-panic-reset" in strlist(nodes[n].get("compatible"))]
marker_props = [n for n in order if "samsung,trial-panic-reset" in nodes[n]]
marker_on = [n for n in marker_nodes if available(n)]
chosen = nodes.get("/chosen", {})
nonce_raw = chosen.get("crownlte,panic-test-nonce")
psci = strlist(nodes.get("/psci", {}).get("compatible"))

manifest = None
if a.pack:
    try:
        manifest = json.load(open(os.path.join(a.pack, "manifest.json")))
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
linked = None
if a.objects:
    out = subprocess.run(["ar", "t", a.objects], capture_output=True, text=True)
    if out.returncode:
        die("ar t %s: %s" % (a.objects, out.stderr.strip()))
    base = os.path.dirname(os.path.abspath(a.objects)) + "/"
    linked = set(x[len(base):] if x.startswith(base) else x for x in out.stdout.split())

PAT = (r"register_restart_handler\(|SYS_OFF_MODE_RESTART\b|"
       r"register_prioritized_restart_handler\(")
files = sorted(set(l.split(":", 2)[1] for l in
                   git("grep", "-n", "-E", PAT, rev, "--", "*.c").splitlines() if l))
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

def nb_priority(text, nb):
    """priority of a notifier_block named by register_restart_handler's argument"""
    m = re.fullmatch(r"&\s*([A-Za-z_]\w*)", nb)
    found = []
    if m:
        name = m.group(1)
        s = re.search(r"\b%s\s*=\s*\{(.*?)\};" % re.escape(name), text, re.S)
        if s:
            p = re.search(r"\.priority\s*=\s*([^,\n]+)", s.group(1))
            if p:
                found.append(p.group(1))
        found += re.findall(r"\b%s\.priority\s*=\s*([^;]+);" % re.escape(name), text)
    else:
        m = re.fullmatch(r"&\s*[\w>.\-]*?(?:->|\.)(\w+)", nb)
        if m:
            found += re.findall(r"(?:->|\.)%s\.priority\s*=\s*([^;]+);" % re.escape(m.group(1)), text)
    return found

def watchdog_prio():
    """watchdog_core: the highest watchdog_set_restart_priority() in linked code"""
    vals = []
    for l in git("grep", "-n", "-E", r"watchdog_set_restart_priority\(", rev, "--", "*.c").splitlines():
        f = l.split(":", 2)[1]
        if f == "drivers/watchdog/watchdog_core.c":
            continue
        if linked is not None and f[:-2] + ".o" not in linked:
            continue
        m = re.search(r"watchdog_set_restart_priority\(([^,]+),([^)]+)\)", l)
        v = evalprio(m.group(2)) if m else None
        if v is None:
            return None, l
        vals.append(v)
    return max(vals + [0]), "watchdog_set_restart_priority() in linked drivers, default 0"

DT_ONLY = {"drivers/mmc/core/pwrseq_emmc.c": "mmc-pwrseq-emmc"}
GUARD = ("drivers/soc/samsung/exynos9810-diagnostic-restart.c", "&diagnostic_guard")
waivers = set(a.waive)
bad = 0
for f in files:
    if f == "kernel/reboot.c" or not f.endswith(".c"):
        continue			# the API itself
    if linked is not None and f[:-2] + ".o" not in linked:
        continue
    text = git("show", "%s:%s" % (rev, f))
    for m in re.finditer(r"\b(devm_)?(register_restart_handler|register_sys_off_handler|"
                         r"register_prioritized_restart_handler)\s*\(", text):
        line = text.count("\n", 0, m.start()) + 1
        args = call_args(text, m.end() - 1)
        if args is None:
            continue
        fn, devm = m.group(2), bool(m.group(1))
        if devm:
            args = args[1:]
        where = "%s:%d" % (f, line)
        if fn == "register_sys_off_handler":
            if not args or args[0] != "SYS_OFF_MODE_RESTART":
                continue
            exprs, label = [args[1]], args[1]
        elif fn == "register_prioritized_restart_handler":
            exprs, label = [args[0]], args[0]
        elif devm:			# devm_register_restart_handler(): default
            exprs, label = ["SYS_OFF_PRIO_DEFAULT"], "default"
        else:
            if (f, args[0]) == GUARD:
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
        key = "%s:%s" % (f, args[0].lstrip("&").strip())
        if prio < 255:
            rep(None, S, "restart handler %s %s: priority %d" % (where, label, prio))
        elif f in DT_ONLY and not any(DT_ONLY[f] in strlist(nodes[n].get("compatible"))
                                      for n in order if available(n)):
            rep(None, S, "restart handler %s %s: priority %d, registered only with a "
                "%s node, none in the DTB" % (where, label, prio, DT_ONLY[f]))
        elif key in waivers:
            rep("w", S, "restart handler %s %s: priority %d (--waive %s)" % (where, label, prio, key))
        else:
            bad += 1
            rep(False, S, "restart handler %s %s: priority %d >= 255 (waiver key %s)" %
                (where, label, prio, key))
rep(bad == 0, S, "no restart handler at priority >= 255 other than the guard%s" %
    ("" if linked is None else " (linked objects only)"))
rep(None, S, "DTB /psci compatible: %s" % (", ".join(psci) or "(none)"))
if a.pack:
    mp = mget("psci_compatible")
    mp = [mp] if isinstance(mp, str) else mp
    rep(mp == psci, S, "manifest psci_compatible %r equals the DTB's" % (mp,))

# ---- S2 / S3 --------------------------------------------------------------
has_trial_str = b"trial panic reset: " in image
has_pt_str = b"panic-test: " in image
if a.mode == "trial":
    S = "S2"
    rep(not marker_nodes or cfg.get("CROWNLTE_TRIAL_PANIC_RESET") == "y", S,
        "marker in DTB (%s) => CONFIG_CROWNLTE_TRIAL_PANIC_RESET=y (%s)" %
        (", ".join(marker_nodes) or "none", cfg.get("CROWNLTE_TRIAL_PANIC_RESET", "not set")))
    rep(not marker_props, S, "no samsung,trial-panic-reset property (the marker is a node)%s" %
        (": " + ", ".join(marker_props) if marker_props else ""))
    for n in marker_on:
        r = reg0(n)
        rep(r == (0x14060000, 0x4000), S, "marker %s reg %s is 0x14060000/0x4000" %
            (n, "%#x/%#x" % r if r else "unreadable"))
    nonce = None
    if nonce_raw is not None:
        ok = len(nonce_raw) == 17 and nonce_raw[16:] == b"\0" and HEX16.fullmatch(nonce_raw[:16].decode("ascii", "replace"))
        nonce = nonce_raw[:16].decode("ascii", "replace") if ok else None
        rep(bool(ok), S, "/chosen crownlte,panic-test-nonce is 16 lowercase hex (%r)" % nonce_raw)
        rep(cfg.get("CROWNLTE_PANIC_TEST") == "y", S,
            "nonce in DTB => CONFIG_CROWNLTE_PANIC_TEST=y (%s)" % cfg.get("CROWNLTE_PANIC_TEST", "not set"))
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
    rep(not marker_nodes and not marker_props, S, "DTB: no samsung,trial-panic-reset")
    rep(nonce_raw is None, S, "DTB: no /chosen crownlte,panic-test-nonce")
    tp = ["%s:%s" % (n, p) for n in order for p in nodes[n]
          if p.startswith("samsung,trial-") or p.startswith("crownlte,trial-")]
    rep(not tp, S, "DTB: no samsung,trial-* or crownlte,trial-* property%s" %
        (" (" + ", ".join(tp[:6]) + (" ..." if len(tp) > 6 else "") + ")" if tp else ""))

# ---- S4 -----------------------------------------------------------------
if a.pack:
    S = "S4"
    allowed = {"recovery.img", "manifest.json"}
    if a.allow_build_dirs:
        allowed |= {"loader-build.log", "shim-out", "shim-src"}
    try:
        top = sorted(os.listdir(a.pack))
    except OSError as e:
        die(str(e))
    extra = [x for x in top if x not in allowed]
    rep(not extra, S, "pack holds only %s%s" % (", ".join(sorted(allowed)),
        " (extra: " + ", ".join(extra) + ")" if extra else ""))
    for x in ("recovery.img", "manifest.json"):
        rep(os.path.isfile(os.path.join(a.pack, x)), S, "pack has %s" % x)
    forb = []
    for root, dirs, fs in os.walk(a.pack):
        for x in fs + dirs:
            if x.endswith(".tar") or x.endswith(".tar.md5") or x == "boot.img":
                forb.append(os.path.relpath(os.path.join(root, x), a.pack))
    rep(not forb, S, "no .tar, .tar.md5 or boot.img in the pack%s" % (" (" + ", ".join(forb) + ")" if forb else ""))
    rep(isinstance(manifest, dict), S, "manifest.json is a JSON object%s" %
        ("" if isinstance(manifest, dict) else " (%s)" % manifest))
    rimg = os.path.join(a.pack, "recovery.img")
    rh = sha256(rimg) if os.path.isfile(rimg) else None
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
