#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""pack-panic.py: build one panic-restart trial pack (design r8 A6, A10.2).

  pack-panic.py <step> <work-dir-name> --build <kernel build dir>
      --commit <full sha> --src <kernel git tree> --ledger-dir <dir>
      [--waive PATH:NOTIFIER]...
  pack-panic.py --check-tables

<step> is one A10.2 run (STEPS). The pack goes to
/mnt/ssd/host-builds/kernel-upgrade/rom-ram/<work-dir-name>, which must not
exist, and holds only recovery.img and manifest.json (A6 S4). The loader
build (a detached worktree of the shim repository, its output and the
build log) happens in a private directory under /tmp, removed at the end;
the shim worktree is removed with `git worktree remove` on the path this
run added. At the end check-panic-pack.sh (the one beside this file) runs
on the pack with --pack, --vmlinux, --commit and --step; if it fails, the
pack is removed and this run fails. --ledger-dir is passed to it (a copy
of the PC ledger, A8.4; this script never creates the ledger).

Derived from rom-ram/pack-rom-ram.py (sha256 ce5d2001...; not in git, it
builds the Wi-Fi sleep packs and stays unchanged). Kept from it (same code
where possible): the parent RECOVERY image a8198be0... and its hash check,
the shim config f2b33db7... and its hash check, the loader build (detached
shim worktree, blob/ copies, out-of-tree make with the same arguments,
300 s timeout), the banner-in-loader and loader-size checks, the boot image
layout (parent header with kernel_size and the id rewritten, parts page
aligned, SEANDROIDENFORCE, zero fill to the parent's length), the
independent re-parse and the changed-header-bytes check, and every
manifest key it writes. Changed:
- no defaults and no environment: KO, SHIM, DTB_NAME, RAMDISK,
  RAMDISK_SHA256, PURPOSE and KERNEL_SOURCE are refused if set; the shim
  is bbea9590 (the bounce to BOOT; pack-rom-ram.py defaults to fa18bcf4),
  the ramdisk the validated trial ramdisk build-60 2ff23fe1 (its default is
  the older delayed-UFS one), the build dir, commit and source tree are
  required arguments;
- the DTB is not taken from the build: it is made here from the validated
  base trial DTB 09d59e45 for the step (STEPS: the A10 variant's
  properties removed, a fresh /chosen crownlte,panic-test-nonce, the
  samsung,trial-panic-reset marker on the guard's diagnostic-restart node
  iff the step has it on) and re-parsed against the base;
- the Image must carry one release ending in -g<12 hex> (no -dirty) that
  is a prefix of --commit, and its embedded config (IKCFG) must be the
  trial config 4746e466 (banner "-crownlte-diag+" no longer accepted);
- the build products stay out of the pack directory (no shim-src/,
  shim-out/, loader-build.log there), and the pack is written only after
  the loader is built and re-parsed;
- new manifest keys: step, dtb_variant, panic_reset, panic_test,
  panic_test_nonce, kernel_commit, kernel_release, psci_compatible (the
  DTB's /psci compatible), daily_boot_sha256 (gekko backups-20261103/
  BOOT.img, must start bab7272a), base_dtb_sha256, trial_config_sha256,
  packer_sha256 and checker_sha256; purpose and kernel_source are written
  from the inputs, not from the environment;
- the no-op `need(b'ACPM channel quarantined' in img or True, '')` is gone.

STEPS and VARIANTS are copies of the checker's; every run (and
--check-tables) reads the checker's literals and refuses if they differ.
"""
import argparse, ast, hashlib, json, os, re, shutil, struct, subprocess, sys, tempfile, zlib
from pathlib import Path

# the old packer's environment inputs: none may be set (no silent override)
ENV_OVERRIDES = ("KO", "SHIM", "DTB_NAME", "RAMDISK", "RAMDISK_SHA256", "PURPOSE", "KERNEL_SOURCE")
for e in ENV_OVERRIDES:
    if e in os.environ:
        sys.exit("FAIL: environment override %s= is set; pack-panic.py takes none (unset it)" % e)

sha = lambda b: hashlib.sha256(b).hexdigest()
def need(c, m):
    if not c:
        raise Failure(m)
class Failure(Exception):
    pass

HERE = Path(__file__).resolve().parent
CHECKER = HERE / 'check-panic-pack.sh'

# A10.2 run table, Pack column (copy of the checker's; checked below)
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
# A10 DTB variants: (node, property) removed from the base (copy of the checker's)
VARIANTS = {
    "no-sleep": (("/soc@0/usi@143600c0/i2c@14360000/battery-monitor@36",
                  "samsung,trial-suspend-on-charger"),
                 ("/exynos9810-sleep", "samsung,trial-deep-on-usb-host"),
                 ("/exynos9810-sleep", "samsung,trial-sleep-plan")),
    "s2i": (("/exynos9810-sleep", "samsung,trial-sleep-plan"),),
}
DIAG_COMPAT = "samsung,exynos9810-crownlte-diagnostic-restart"
MARKER = "samsung,trial-panic-reset"
NONCE = "crownlte,panic-test-nonce"

# fixed inputs (pinned by hash)
R = Path('/root/kernel-upgrade')
K = Path('/mnt/ssd/host-builds/kernel-upgrade')
OUT_ROOT = K / 'rom-ram'
SHIM_REPO = R / 'boot-shim/crownlte-usi-reset-diagnostic'
SHIM = 'bbea9590ba9bf57c673cee723e4e6817c08cdea7'
SHIM_CFG = R / 'build/crownlte-shim-usi-reset-diagnostic/.config'
SHIM_CFG_SHA256 = 'f2b33db7002e1ec28417ec5b9e12a839c61fac0b2e5d0391f7fe12b1cc9cd4e9'
PARENT = K / 'acpm-q-parent-delayed-ufs-recovery.img'   # copied from artifacts
PARENT_SHA256 = 'a8198be0edb624a1a609538d4dab6e67ca47ca702dedf3e455e16ba5b009d8da'
# the r13/r14/r15 trial ramdisk (the r15 manifest's ramdisk_path)
RAMDISK = K / 'rom-ram/build-60/diagnostic-initramfs.cpio.gz'
RAMDISK_SHA256 = '2ff23fe1a0b7983ebd17c5b71cbd54d76b655937f75928f7c0cf86aa26a80a37'
BASE_DTB = Path('/mnt/ssd/int16-tools/ko-sleepu-r13/arch/arm64/boot/dts/exynos/'
                'exynos9810-crownlte-romram-v23a-int16-sleepu.dtb')
BASE_DTB_SHA256 = '09d59e45e192a3a19785983a8973ef1400df29e8f57883511118f551697c605e'
# the checker's other two references (it pins their hashes itself)
REF_RECOVERY = K / 'rom-ram/pack-romram-int16-sleepu-r15/recovery.img'
BASE_CONFIG = Path('/mnt/ssd/int16-tools/ko-sleepu-r13/config')
# the config embedded in the trial Image: the base config 31502178 with
# CROWNLTE_TRIAL_PANIC_RESET=y, CROWNLTE_PANIC_TEST=y, LOCALVERSION_AUTO=y
# (the checker's CFG_ALLOW); a deliberate config change updates this hash
TRIAL_CONFIG_SHA256 = '4746e466e692f48ab6e4a1f3a4496e532338cfb0e2f7e1a0b485268456728754'
# BOOT as the daily OS has it (A10 preflight: the gekko backup, 57671680 bytes)
DAILY_BOOT = K / 'backups-20261103/BOOT.img'
DAILY_BOOT_PREFIX = 'bab7272a'
RESTORE_RECOVERY_SHA256 = '8763860c11a272cb6c341f2fc561e38adb5ea621a16ef7a5b083d9b6d28a8a0e'


def checker_literals():
    """the checker's module-level literals, read from its Python heredoc"""
    t = CHECKER.read_text()
    head = "exec python3 -I - \"$@\" <<'PY'\n"
    need(t.count(head) == 1 and t.endswith("\nPY\n"), 'checker %s: Python heredoc not found' % CHECKER)
    body = t[t.index(head) + len(head):-len("PY\n")]
    got = {}
    for n in ast.parse(body).body:
        if isinstance(n, ast.Assign) and len(n.targets) == 1 and isinstance(n.targets[0], ast.Name):
            try:
                got[n.targets[0].id] = ast.literal_eval(n.value)
            except ValueError:
                pass
    return got

def check_tables():
    c = checker_literals()
    for name, mine in (("STEPS", STEPS), ("VARIANTS", VARIANTS), ("DIAG_COMPAT", DIAG_COMPAT),
                       ("MARKER", MARKER), ("NONCE", NONCE), ("BASE_DTB_SHA256", BASE_DTB_SHA256),
                       ("SHIM_COMMIT", SHIM), ("RAMDISK_SHA256", RAMDISK_SHA256),
                       ("PARENT_SHA256", PARENT_SHA256)):
        need(c.get(name) == mine, '%s differ from the checker\'s (%s): %r here, %r there' %
             (name, CHECKER, mine, c.get(name)))


# ---- a flattened device tree: parse, edit, compare ------------------------
def fdt_parse(d):
    """(header, rsvmap bytes, [(path, [(name, value)])] in pre-order)"""
    need(len(d) >= 40 and struct.unpack('>I', d[:4])[0] == 0xd00dfeed, 'DTB magic')
    hdr = struct.unpack('>10I', d[:40])
    _, total, off_st, off_str, off_rsv, ver, lcv, cpu, sz_str, sz_st = hdr
    need(ver >= 17 and total <= len(d) and off_st + sz_st <= total and off_str + sz_str <= total,
         'DTB header (version %d)' % ver)
    p = off_rsv
    while struct.unpack_from('>QQ', d, p) != (0, 0):
        p += 16
    rsv = d[off_rsv:p + 16]
    def cstr(o, lim):
        return d[o:d.index(b'\0', o, lim)].decode('ascii')
    nodes, stack, p, end = [], [], off_st, off_st + sz_st
    while True:
        need(p + 4 <= end, 'DTB: no FDT_END')
        tag = struct.unpack_from('>I', d, p)[0]
        p += 4
        if tag == 1:
            name = cstr(p, end)
            p = (p + len(name) + 1 + 3) & ~3
            path = '/' if not stack else stack[-1].rstrip('/') + '/' + name
            need(all(path != n for n, _ in nodes), 'DTB: duplicate node %s' % path)
            stack.append(path)
            nodes.append((path, []))
        elif tag == 2:
            need(stack, 'DTB: FDT_END_NODE outside a node')
            stack.pop()
        elif tag == 3:
            ln, no = struct.unpack_from('>II', d, p)
            p += 8
            need(stack and p + ln <= end and no < sz_str, 'DTB: bad property record')
            nodes[[n for n, _ in nodes].index(stack[-1])][1].append((cstr(off_str + no, off_str + sz_str), d[p:p + ln]))
            p = (p + ln + 3) & ~3
        elif tag == 4:
            pass
        elif tag == 9:
            need(not stack, 'DTB: FDT_END inside a node')
            break
        else:
            raise Failure('DTB: bad tag %#x' % tag)
    return hdr, rsv, nodes

def fdt_edit(d, remove, add):
    """d with each (path, name) of remove deleted (each must exist once)
    and each (path, name, value) of add appended after the node's last
    property (the property must not exist); header version, boot cpu and
    /memreserve/ kept, strings block kept with new names appended"""
    hdr = struct.unpack('>10I', d[:40])
    _, total, off_st, off_str, off_rsv, ver, lcv, cpu, sz_str, sz_st = hdr
    _, rsv, _ = fdt_parse(d)
    strings = bytearray(d[off_str:off_str + sz_str])
    def stroff(name):
        b = name.encode('ascii') + b'\0'
        if strings.startswith(b):
            return 0
        i = strings.find(b'\0' + b)
        if i >= 0:
            return i + 1
        strings.extend(b)
        return len(strings) - len(b)
    def prop(name, val):
        return struct.pack('>III', 3, len(val), stroff(name)) + val + bytes(-len(val) % 4)
    pend = {}
    for path, name, val in add:
        pend.setdefault(path, []).append((name, val))
    removed, added = [], []
    out, stack, done, p = bytearray(), [], [], off_st
    def flush(i):			# the node's additions, once, after its properties
        if not done[i]:
            for name, val in pend.get(stack[i], ()):
                out.extend(prop(name, val))
                added.append((stack[i], name))
            done[i] = True
    while True:
        tag = struct.unpack_from('>I', d, p)[0]
        q = p + 4
        if tag == 1:
            name = d[q:d.index(b'\0', q)].decode('ascii')
            q = (q + len(name) + 1 + 3) & ~3
            if stack:
                flush(len(stack) - 1)
            stack.append('/' if not stack else stack[-1].rstrip('/') + '/' + name)
            done.append(False)
            out.extend(d[p:q])
        elif tag == 2:
            flush(len(stack) - 1)
            stack.pop()
            done.pop()
            out.extend(d[p:q])
        elif tag == 3:
            ln, no = struct.unpack_from('>II', d, q)
            name = d[off_str + no:d.index(b'\0', off_str + no)].decode('ascii')
            q = (q + 8 + ln + 3) & ~3
            if (stack[-1], name) in remove:
                removed.append((stack[-1], name))
            else:
                need((stack[-1], name) not in [(x, y) for x, y, _ in add], 'DTB: %s:%s exists already' %
                     (stack[-1], name))
                out.extend(d[p:q])
        elif tag == 4:
            out.extend(d[p:q])
        elif tag == 9:
            out.extend(d[p:q])
            break
        p = q
    need(sorted(removed) == sorted(remove), 'DTB removals: found %s, want each of %s once' % (removed, remove))
    need(sorted(added) == sorted((x, y) for x, y, _ in add), 'DTB additions: made %s, want %s' % (added, add))
    st = 40 + len(rsv)
    blob = bytearray(struct.pack('>10I', 0xd00dfeed, st + len(out) + len(strings), st, st + len(out), 40,
                                 ver, lcv, cpu, len(strings), len(out)))
    blob += rsv + out + strings
    return bytes(blob)


def ikconfig(d):
    """the build config the Image carries between IKCFG_ST and IKCFG_ED"""
    need(d.count(b'IKCFG_ST') == 1 and d.count(b'IKCFG_ED') == 1, 'Image: one IKCFG block (CONFIG_IKCONFIG=y)')
    s = d.index(b'IKCFG_ST') + 8
    z = zlib.decompressobj(31)
    c = z.decompress(d[s:], 8 << 20)
    need(z.eof and d[len(d) - len(z.unused_data):].startswith(b'IKCFG_ED'), 'Image: IKCFG gzip member')
    return c


def main():
    ap = argparse.ArgumentParser(prog='pack-panic.py')
    ap.add_argument('step', choices=list(STEPS))
    ap.add_argument('name', help='pack directory name under %s (must not exist)' % OUT_ROOT)
    ap.add_argument('--build', required=True, help='kernel build dir (arch/arm64/boot/Image, vmlinux)')
    ap.add_argument('--commit', required=True, help='full sha the Image was built from')
    ap.add_argument('--src', required=True, help='kernel git tree holding --commit')
    ap.add_argument('--ledger-dir', required=True, help='copy of the PC panic-test ledger, for the checker')
    ap.add_argument('--waive', action='append', default=[], help='passed to the checker')
    a = ap.parse_args()

    check_tables()
    variant, panic_reset = STEPS[a.step]
    need(re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9._-]*', a.name) is not None, 'work dir name %r: one plain path component' % a.name)
    W = OUT_ROOT / a.name
    need(not os.path.lexists(W), 'work dir exists')
    need(re.fullmatch(r'[0-9a-f]{40}', a.commit) is not None, '--commit must be a full 40-hex sha')
    rc = subprocess.run(['git', '-C', a.src, 'rev-parse', '--verify', '--quiet', a.commit + '^{commit}'],
                        capture_output=True, text=True)
    need(rc.returncode == 0 and rc.stdout.strip() == a.commit, '--commit %s is a commit in --src %s' % (a.commit, a.src))
    need(os.path.isdir(a.ledger_dir), '--ledger-dir %s is a directory' % a.ledger_dir)
    build = Path(a.build)
    image_p, vmlinux_p = build / 'arch/arm64/boot/Image', build / 'vmlinux'
    for p in (image_p, vmlinux_p, PARENT, SHIM_CFG, RAMDISK, BASE_DTB, DAILY_BOOT, REF_RECOVERY, BASE_CONFIG):
        need(p.is_file() and not p.is_symlink(), '%s is a regular file' % p)

    need(sha(PARENT.read_bytes()) == PARENT_SHA256, 'parent image hash')
    need(sha(SHIM_CFG.read_bytes()) == SHIM_CFG_SHA256, 'shim config hash')
    rd = RAMDISK.read_bytes()
    need(sha(rd) == RAMDISK_SHA256, 'ramdisk hash')
    need(len(rd) < 0x03000000, 'initrd size')
    base = BASE_DTB.read_bytes()
    need(sha(base) == BASE_DTB_SHA256, 'base DTB hash')
    h = hashlib.sha256()
    with open(DAILY_BOOT, 'rb') as f:
        for blk in iter(lambda: f.read(1 << 20), b''):
            h.update(blk)
    daily_boot = h.hexdigest()
    need(daily_boot.startswith(DAILY_BOOT_PREFIX), 'daily BOOT backup hash starts %s' % DAILY_BOOT_PREFIX)

    img = image_p.read_bytes()
    need(img[56:60] == b'ARM\x64', 'Image magic')
    rels = sorted(set(re.findall(rb'Linux version (\S+) \(', img)))
    need(len(rels) == 1, 'Image banners name one release (%s)' % b', '.join(rels).decode('ascii', 'replace'))
    release = rels[0].decode('ascii')
    m = re.fullmatch(r'.+-g([0-9a-f]{12})', release)
    need(m is not None and 'dirty' not in release, 'release %s ends in -g<12 hex>, no -dirty' % release)
    need(a.commit.startswith(m.group(1)), 'release hash %s is a prefix of --commit %s' % (m.group(1), a.commit))
    banner_at = img.find(b'Linux version ' + rels[0] + b' (')
    need(banner_at > 0, 'banner')
    banner = img[banner_at:img.index(b'\n', banner_at)].decode()
    need(sha(ikconfig(img)) == TRIAL_CONFIG_SHA256, 'Image embedded config is the trial config %s' %
         TRIAL_CONFIG_SHA256[:16])

    # the step DTB: the base, the variant's removals, the nonce, the marker iff on
    _, _, bnodes = fdt_parse(base)
    bprops = dict(bnodes)
    def compat(props):
        v = dict(reversed(props)).get('compatible', b'')
        return [s.lower() for s in v.decode('ascii', 'replace').split('\0')[:-1]]
    diag = next((n for n, pr in bnodes if DIAG_COMPAT in compat(pr)), None)
    need(diag is not None, 'base DTB has a diagnostic-restart node')
    st = dict(reversed(bprops[diag])).get('status')
    need(st is None or st.split(b'\0')[0] in (b'okay', b'ok'), 'base diagnostic-restart node available')
    need('/chosen' in bprops, 'base DTB has /chosen')
    nonce = os.urandom(8).hex()
    need(re.fullmatch(r'[0-9a-f]{16}', nonce) is not None, 'nonce')
    remove = list(VARIANTS[variant])
    add = [('/chosen', NONCE, nonce.encode('ascii') + b'\0')]
    if panic_reset == 'on':
        add.append((diag, MARKER, b''))
    dtb = fdt_edit(base, remove, add)
    _, _, tnodes = fdt_parse(dtb)
    want = [(n, [x for x in pr if (n, x[0]) not in remove] + [(y, v) for x_, y, v in add if x_ == n])
            for n, pr in bnodes]
    need(tnodes == want, 'step DTB re-parse equals the base with exactly the step\'s changes')
    hb, hd = fdt_parse(base)[0], fdt_parse(dtb)[0]
    need(hb[5:8] == hd[5:8] and fdt_parse(base)[1] == fdt_parse(dtb)[1], 'step DTB header and /memreserve/ as the base')
    psci = dict(tnodes).get('/psci')
    need(psci is not None, 'DTB has /psci')
    pv = dict(reversed(psci)).get('compatible')
    need(pv is not None and pv.endswith(b'\0'), 'DTB /psci compatible')
    psci_compatible = [s.decode('ascii') for s in pv.split(b'\0')[:-1]]
    dtb_name = 'panic-%s-%s-marker-%s.dtb' % (a.step, variant, panic_reset)

    T = Path(tempfile.mkdtemp(prefix='pack-panic-%s.' % a.name, dir='/tmp'))
    S, O = T / 'shim-src', T / 'shim-out'
    added_wt = False
    out_written = False
    try:
        (T / dtb_name).write_bytes(dtb)
        inputs = {'Image': image_p, 'dtb': T / dtb_name, 'ramdisk': RAMDISK}
        subprocess.run(['git', '-C', str(SHIM_REPO), 'worktree', 'add', '--detach', str(S), SHIM], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        added_wt = True
        need(subprocess.check_output(['git', '-C', str(S), 'rev-parse', 'HEAD']).decode().strip() == SHIM, 'shim commit')
        (S / 'blob').mkdir(exist_ok=True)
        for n, p in inputs.items():
            shutil.copyfile(p, S / 'blob' / n)
        tracked = subprocess.check_output(['git', '-C', str(S), 'ls-files']).decode().splitlines()
        for d in {str(Path(t).parent) for t in tracked}:
            (O / d).mkdir(parents=True, exist_ok=True)
        shutil.copyfile(SHIM_CFG, O / '.config')
        cmd = ['make', '-C', str(S), 'O=' + str(O), 'ARCH=aarch64', 'CROSS_COMPILE=aarch64-linux-gnu-',
               'CFLAGS_KERNEL=-Werror', 'KERNEL_PATH=' + str(S / 'blob/Image'), 'DT_PATH=' + str(S / 'blob/dtb'),
               'RAMDISK_PATH=' + str(S / 'blob/ramdisk'), '-j1']
        with open(T / 'loader-build.log', 'w') as log:
            rc = subprocess.run(cmd, stdout=log, stderr=subprocess.STDOUT, timeout=300).returncode
        if rc != 0:
            sys.stderr.write((T / 'loader-build.log').read_text(errors='replace')[-4000:])
        need(rc == 0, 'loader build (log tail above)')
        loader = (O / 'uniLoader').read_bytes()
        need(loader.find(banner.encode()) > 0, 'banner embedded in loader')
        need(0x87000000 + len(loader) < 0x92000000, 'loader overlaps kernel payload address')

        # Pack: parent layout, kernel replaced.
        parent = PARENT.read_bytes()
        page = struct.unpack_from('<I', parent, 36)[0]
        need(page == 2048 and parent[:8] == b'ANDROID!', 'parent header')
        al = lambda v: (v + page - 1) // page * page
        pos, parts = page, {}
        for name, field in [('kernel', 8), ('ramdisk', 16), ('second', 24), ('dt', 40)]:
            ln = struct.unpack_from('<I', parent, field)[0]
            parts[name] = parent[pos:pos + ln]
            pos += al(ln)
        need(parent[pos:pos + 16] == b'SEANDROIDENFORCE', 'parent trailer')
        parts['kernel'] = loader
        hdr = bytearray(parent[:page])
        struct.pack_into('<I', hdr, 8, len(loader))
        digest = hashlib.sha1()
        for name in ['kernel', 'ramdisk', 'second', 'dt']:
            if name != 'dt' or parts['dt']:
                digest.update(parts[name]); digest.update(struct.pack('<I', len(parts[name])))
        hdr[576:608] = digest.digest() + bytes(12)
        body = bytearray(hdr)
        for name in ['kernel', 'ramdisk', 'second', 'dt']:
            body += parts[name] + bytes(al(len(parts[name])) - len(parts[name]))
        body += b'SEANDROIDENFORCE'
        need(len(body) <= len(parent), 'image too large for partition')
        body += bytes(len(parent) - len(body))
        out = bytes(body)

        # Independent re-parse.
        pos2 = page
        for name, field in [('kernel', 8), ('ramdisk', 16), ('second', 24), ('dt', 40)]:
            ln = struct.unpack_from('<I', out, field)[0]
            need(out[pos2:pos2 + ln] == parts[name], 'reparse ' + name)
            pos2 += al(ln)
        need(out[pos2:pos2 + 16] == b'SEANDROIDENFORCE' and not any(out[pos2 + 16:]), 'reparse trailer')
        changed = [i for i in range(page) if out[i] != parent[i]]
        need(all(8 <= i < 12 or 576 <= i < 608 for i in changed), 'unexpected header bytes changed')

        manifest = {
            'purpose': 'panic-restart trial pack for A10.2 step %s (design r8): %s DTB (base %s with %s '
                       'removed), samsung,trial-panic-reset %s, /chosen crownlte,panic-test-nonce; trial '
                       'Image %s' % (a.step, variant, BASE_DTB_SHA256[:8],
                                     ', '.join(p for _, p in VARIANTS[variant]), panic_reset, release),
            'kernel_source': '%s at %s' % (a.src, a.commit),
            'ramdisk_path': str(RAMDISK), 'kernel_build_dir': str(build), 'dtb_name': dtb_name,
            'kernel_banner': banner, 'Image_sha256': sha(img), 'loader_sha256': sha(loader),
            'dtb_sha256': sha(dtb), 'ramdisk_sha256': RAMDISK_SHA256, 'shim_commit': SHIM,
            'parent_recovery_sha256': sha(parent), 'recovery_sha256': sha(out), 'recovery_bytes': len(out),
            'restore_recovery_sha256': RESTORE_RECOVERY_SHA256,
            'header_bytes_changed': [min(changed), max(changed)] if changed else [],
            'step': a.step, 'dtb_variant': variant, 'panic_reset': panic_reset, 'panic_test': 'on',
            'panic_test_nonce': nonce, 'kernel_commit': a.commit, 'kernel_release': release,
            'psci_compatible': psci_compatible, 'daily_boot_sha256': daily_boot,
            'base_dtb_sha256': BASE_DTB_SHA256, 'trial_config_sha256': TRIAL_CONFIG_SHA256,
            'packer_sha256': sha(Path(__file__).read_bytes()), 'checker_sha256': sha(CHECKER.read_bytes()),
        }
        os.mkdir(W)
        out_written = True
        with open(W / 'recovery.img', 'xb') as f:
            f.write(out)
        with open(W / 'manifest.json', 'x') as f:
            f.write(json.dumps(manifest, indent=2) + '\n')

        chk = [str(CHECKER), '--mode', 'trial', '--image', str(image_p), '--dtb', str(T / dtb_name),
               '--src', a.src, '--commit', a.commit, '--vmlinux', str(vmlinux_p), '--ledger-dir', a.ledger_dir,
               '--base-dtb', str(BASE_DTB), '--ref-recovery', str(REF_RECOVERY), '--base-config', str(BASE_CONFIG),
               '--pack', str(W), '--expect-recovery-sha256', sha(out), '--step', a.step]
        for x in a.waive:
            chk += ['--waive', x]
        sys.stdout.flush()
        rc = subprocess.run(chk, timeout=900).returncode
        need(rc == 0, 'check-panic-pack.sh on the pack (exit %d)' % rc)
        out_written = False		# keep it
        print('pack %s: step %s, %s, marker %s, recovery_sha256 %s' % (W, a.step, variant, panic_reset, sha(out)))
    finally:
        if out_written:			# a failed pack is never left behind
            for x in ('recovery.img', 'manifest.json'):
                if os.path.lexists(W / x):
                    os.unlink(W / x)
            os.rmdir(W)
            print('removed the failed pack %s' % W, file=sys.stderr)
        cleanup(T, S, added_wt)


def cleanup(T, S, added_wt):
    """remove the blob copies, the shim worktree this run added (by its
    path, without --force) and the private directory"""
    for n in ('Image', 'dtb', 'ramdisk'):
        p = S / 'blob' / n
        if p.is_file() and not p.is_symlink():
            p.unlink()
    if (S / 'blob').is_dir() and not any((S / 'blob').iterdir()):
        (S / 'blob').rmdir()
    if added_wt:
        r = subprocess.run(['git', '-C', str(SHIM_REPO), 'worktree', 'remove', str(S)],
                           capture_output=True, text=True)
        if r.returncode != 0:
            sys.exit('FAIL: git worktree remove %s: %s (left in place with %s)' % (S, r.stderr.strip(), T))
    shutil.rmtree(T)


if __name__ == '__main__':
    try:
        if sys.argv[1:] == ['--check-tables']:
            check_tables()
            print('pack-panic.py: STEPS and VARIANTS agree with %s (and the pinned hashes)' % CHECKER)
        else:
            main()
    except Failure as e:
        sys.exit('FAIL: %s' % e)
