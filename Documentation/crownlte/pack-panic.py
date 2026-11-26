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
build (the shim commit exported with `git archive` into shim-src/, its
output and the build log) happens in a private directory under /tmp; no
worktree is added, so nothing is registered in the shim repository and an
interrupted run leaves nothing there. The pack is written to a private
staging directory beside the final one (same filesystem,
rom-ram/.pack-panic-staging.<name>.XXXXXXXX) and check-panic-pack.sh (the
one beside this file) runs on it with --pack, --vmlinux, --commit and
--step; --ledger-dir is passed to it (a copy of the PC ledger, A8.4; this
script never creates the ledger). Both private directories are made by
tempfile.mkdtemp (created atomically under a fresh name, mode 0700; an
existing directory of that name is never taken over) and registered for
cleanup only once made; the cleanup removes only registered paths. Then
the private directory is removed, and only if the checker passed and that
cleanup is complete is the staging directory renamed to the final name in
one renameat2(RENAME_NOREPLACE) (refused if the final name exists by then).
On any failure, and on SIGINT, SIGTERM or SIGHUP (an inherited ignore of
SIGINT or SIGHUP is kept), the running child's process group is killed,
the private directory and the staging directory are removed and no final
directory exists; a rerun with the same name then works. Only SIGKILL or
a power cut can leave a staging or private directory behind (never the
final name, never anything in the shim repository); remove those by their
literal paths.

Derived from rom-ram/pack-rom-ram.py (sha256 ce5d2001...; not in git, it
builds the Wi-Fi sleep packs and stays unchanged). Kept from it (same code
where possible): the parent RECOVERY image a8198be0... and its hash check,
the shim config f2b33db7... and its hash check, the loader build (blob/
copies, out-of-tree make with the same arguments, 300 s timeout), the
banner-in-loader and loader-size checks, the boot image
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
- the Image must be the series' one trial Image (TRIAL_IMAGE_SHA256, the
  checker's pin, checked before anything is built), carry one release
  ending in -g<12 hex> (no -dirty) that is a prefix of --commit, and its
  embedded config (IKCFG) must be the trial config 4746e466 (banner
  "-crownlte-diag+" no longer accepted);
- the build products stay out of the pack directory (no shim-src/,
  shim-out/, loader-build.log there), the pack is written only after the
  loader is built and re-parsed, into staging, and published by a rename
  only after the checker passed and the cleanup is complete;
- the shim source is not a detached worktree (pack-rom-ram.py: `git
  worktree add`, which an interrupt can leave half registered) but the
  commit exported with `git archive` (the commit resolved with rev-parse
  --verify first, every exported file checked against `git ls-tree -r`,
  which also lists the directories for the out-of-tree build instead of
  `ls-files`); make gets GIT_VERSION_TAG= (empty): the shim Makefile's
  `git rev-parse --short HEAD` already gives nothing when make runs in
  the out-of-tree directory, as in every earlier pack (banner
  "uniLoader () - date ..."), and this way it never asks git;
- new manifest keys: step, dtb_variant, panic_reset, panic_test,
  panic_test_nonce, kernel_commit, kernel_release, psci_compatible (the
  DTB's /psci compatible), daily_boot_sha256 (the daily BOOT backup
  DAILY_BOOT, pinned by its full sha256 DAILY_BOOT_SHA256),
  base_dtb_sha256, trial_config_sha256,
  packer_sha256 and checker_sha256; purpose and kernel_source are written
  from the inputs, not from the environment;
- the no-op `need(b'ACPM channel quarantined' in img or True, '')` is gone.

STEPS, VARIANTS and the pinned hashes are copies of the checker's; every
run (and --check-tables) reads the checker's literals and refuses if they
differ.
"""
import argparse, ast, ctypes, hashlib, json, os, re, shutil, signal, stat, struct, subprocess, sys, tempfile, zlib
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

# SIGINT/SIGTERM/SIGHUP end the run through the same cleanup as a failure.
# The first signal is recorded in SIG['got']; unless SIG['defer'] is set it
# also raises Interrupted (a BaseException, so no `except Exception`
# swallows it). Later signals are only ignored. SIG['defer'] is set while a
# child is started (so no child outlives the run unseen) and from the start
# of the cleanup on (so nothing cuts it short); a recorded signal then
# still prevents publishing.
class Interrupted(BaseException):
    pass
SIGNALS = (signal.SIGINT, signal.SIGTERM, signal.SIGHUP)
SIG = {'got': None, 'defer': False}
def on_signal(signum, frame):
    if SIG['got'] is None:
        SIG['got'] = signum
        if not SIG['defer']:
            raise Interrupted(signum)
def catch_signals():
    for s in SIGNALS:
        # an inherited ignore of SIGINT/SIGHUP (a background job, nohup) is kept
        if s != signal.SIGTERM and signal.getsignal(s) == signal.SIG_IGN:
            continue
        signal.signal(s, on_signal)

def run_child(cmd, timeout, **kw):
    """cmd's exit code; the child runs in its own session, and on a
    timeout or a signal its whole process group is killed and reaped
    before the exception goes on (so nothing writes into the build or the
    staging directory while they are removed)"""
    SIG['defer'] = True
    p = subprocess.Popen(cmd, start_new_session=True, **kw)
    try:
        SIG['defer'] = False
        if SIG['got'] is not None:	# arrived while the child was started
            raise Interrupted(SIG['got'])
        return p.wait(timeout=timeout)
    except BaseException as e:
        SIG['defer'] = True		# the cleanup follows
        try:
            os.killpg(p.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        p.wait()
        if isinstance(e, subprocess.TimeoutExpired):
            raise Failure('%s: no exit within %d s (its process group was killed)' % (cmd[0], timeout))
        raise

def make_private(parent, prefix):
    """a new directory parent/<prefix><random> made by tempfile.mkdtemp
    (one mkdir under a fresh name, mode 0700, retried under another name
    if the name exists: an existing directory is never taken over).
    Signals are deferred from here until resume_signals(), which the
    caller calls right after storing the path where the cleanup finds it:
    a directory that exists is always registered, and a path is registered
    only once its directory exists."""
    SIG['defer'] = True
    return Path(tempfile.mkdtemp(prefix=prefix, dir=str(parent)))

def resume_signals():
    SIG['defer'] = False
    if SIG['got'] is not None:		# arrived while deferred
        raise Interrupted(SIG['got'])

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
# the series' one trial Image (A10; the checker's TRIAL_IMAGE_SHA256): the
# f5c107e52 build. A deliberate new trial build re-pins it in the checker
# (and here), and every step already run is re-run on the new Image.
TRIAL_IMAGE_SHA256 = '2a69b4fd6edffa39219cf48bec116ec44faca5dd56bad6d7dff803817fac1dae'
# BOOT as the daily OS has it (A10 preflight: the gekko backup, 57671680 bytes).
# The daily BOOT changed on 2026-11-25 (Magisk core 30.7 -> 31.1, owner-approved):
# the backup of that BOOT, pinned by its full sha256 (the harness's daily-boot.tar
# carries the same image). A new daily BOOT is a deliberate re-pin here.
DAILY_BOOT = K / 'backups-20261125-boot-magisk31/BOOT.img'
DAILY_BOOT_SHA256 = '4588811e3de251a99e4aa93f25a771926b2f0b339c1ecbe2e6a48fcd17b5c0b4'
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
                       ("PARENT_SHA256", PARENT_SHA256), ("TRIAL_IMAGE_SHA256", TRIAL_IMAGE_SHA256)):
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


def git_blob_id(data):
    return hashlib.sha1(b'blob %d\0' % len(data) + data).hexdigest()

def export_shim(T):
    """T/shim-src: the files of the pinned shim commit SHIM, exported with
    `git archive | tar` (no worktree, no .git) and checked file by file
    against `git ls-tree -r` of the commit; returns the commit's file
    names (the ls-tree list, which replaces pack-rom-ram.py's ls-files)"""
    r = subprocess.run(['git', '-C', str(SHIM_REPO), 'rev-parse', '--verify', '--quiet', SHIM + '^{commit}'],
                       capture_output=True, text=True, timeout=120)
    need(r.returncode == 0 and r.stdout.strip() == SHIM, 'shim commit: %s^{commit} in %s resolves to %s' %
         (SHIM, SHIM_REPO, r.stdout.strip() or 'nothing'))
    tree = subprocess.run(['git', '-C', str(SHIM_REPO), 'ls-tree', '-r', '-z', '--full-tree', SHIM],
                          capture_output=True, timeout=120)
    need(tree.returncode == 0, 'git ls-tree -r %s (exit %d)' % (SHIM, tree.returncode))
    want = {}
    for ent in tree.stdout.split(b'\0')[:-1]:
        meta, name = ent.split(b'\t', 1)
        mode, typ, oid = meta.decode('ascii').split(' ')
        need(typ == 'blob' and mode in ('100644', '100755', '120000'),
             'shim commit entry %s: %s %s (only files and symlinks expected)' % (name, mode, typ))
        want[os.fsdecode(name)] = (mode, oid)
    need(want, 'shim commit lists no files')
    S = T / 'shim-src'
    os.mkdir(S, 0o755)
    with open(T / 'shim-export.log', 'w') as log:
        rc = run_child(['/bin/bash', '-c', 'set -o pipefail; git -C "$1" archive --format=tar "$2" | '
                        'tar -x -f - -C "$3" --no-same-owner', 'export-shim', str(SHIM_REPO), SHIM, str(S)],
                       120, stdout=log, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL)
    if rc != 0:
        sys.stderr.write((T / 'shim-export.log').read_text(errors='replace')[-2000:])
    need(rc == 0, 'git archive %s | tar into %s (exit %d)' % (SHIM, S, rc))
    got = set()
    for root, dirs, files in os.walk(S):
        for n in dirs + files:
            p = os.path.join(root, n)
            if n in dirs and not os.path.islink(p):
                continue
            got.add(os.path.relpath(p, S))
    need(got == set(want), 'exported shim files differ from the commit: extra %s, missing %s' %
         (sorted(got - set(want))[:5], sorted(set(want) - got)[:5]))
    for name, (mode, oid) in want.items():
        p = S / name
        st = os.lstat(p)
        if mode == '120000':
            ok = stat.S_ISLNK(st.st_mode) and git_blob_id(os.fsencode(os.readlink(p))) == oid
        else:
            ok = (stat.S_ISREG(st.st_mode) and bool(st.st_mode & stat.S_IXUSR) == (mode == '100755')
                  and git_blob_id(p.read_bytes()) == oid)
        need(ok, 'exported shim file %s is not the commit\'s %s %s' % (name, mode, oid))
    return sorted(want)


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
    catch_signals()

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
    need(daily_boot == DAILY_BOOT_SHA256, 'daily BOOT backup %s has sha256 %s, not the pinned %s' %
         (DAILY_BOOT, daily_boot, DAILY_BOOT_SHA256))

    img = image_p.read_bytes()
    need(sha(img) == TRIAL_IMAGE_SHA256, 'Image %s is the series\' pinned trial Image %s (sha256 %s)' %
         (image_p, TRIAL_IMAGE_SHA256[:16], sha(img)))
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

    um = os.umask(0)
    os.umask(um)
    # T, P: the private dir and the staging dir. Each is set only once its
    # directory exists (make_private) and only what is set is cleaned up.
    T = P = None
    ok = False				# the pack is built and the checker passed
    try:
        T = make_private('/tmp', 'pack-panic-%s.' % a.name)
        resume_signals()
        S, O = T / 'shim-src', T / 'shim-out'
        (T / dtb_name).write_bytes(dtb)
        inputs = {'Image': image_p, 'dtb': T / dtb_name, 'ramdisk': RAMDISK}
        tracked = export_shim(T)
        (S / 'blob').mkdir(exist_ok=True)
        for n, p in inputs.items():
            shutil.copyfile(p, S / 'blob' / n)
        for d in {str(Path(t).parent) for t in tracked}:
            (O / d).mkdir(parents=True, exist_ok=True)
        shutil.copyfile(SHIM_CFG, O / '.config')
        cmd = ['make', '-C', str(S), 'O=' + str(O), 'ARCH=aarch64', 'CROSS_COMPILE=aarch64-linux-gnu-',
               'CFLAGS_KERNEL=-Werror', 'KERNEL_PATH=' + str(S / 'blob/Image'), 'DT_PATH=' + str(S / 'blob/dtb'),
               'RAMDISK_PATH=' + str(S / 'blob/ramdisk'), 'GIT_VERSION_TAG=', '-j1']
        with open(T / 'loader-build.log', 'w') as log:
            rc = run_child(cmd, 300, stdout=log, stderr=subprocess.STDOUT)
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
        # the pack is written to a private staging directory beside the
        # final one (same filesystem: published by one rename) and checked
        # there; the final name appears only after a PASS and the cleanup
        need(not os.path.lexists(W), 'work dir %s appeared during the build' % W)
        P = make_private(OUT_ROOT, '.pack-panic-staging.%s.' % a.name)
        resume_signals()
        with open(P / 'recovery.img', 'xb') as f:
            f.write(out)
        with open(P / 'manifest.json', 'x') as f:
            f.write(json.dumps(manifest, indent=2) + '\n')

        chk = [str(CHECKER), '--mode', 'trial', '--image', str(image_p), '--dtb', str(T / dtb_name),
               '--src', a.src, '--commit', a.commit, '--vmlinux', str(vmlinux_p), '--ledger-dir', a.ledger_dir,
               '--base-dtb', str(BASE_DTB), '--ref-recovery', str(REF_RECOVERY), '--base-config', str(BASE_CONFIG),
               '--pack', str(P), '--expect-recovery-sha256', sha(out), '--step', a.step]
        for x in a.waive:
            chk += ['--waive', x]
        sys.stdout.flush()
        sys.stderr.flush()
        rc = run_child(chk, 900)
        need(rc == 0, 'check-panic-pack.sh on the pack (exit %d)' % rc)
        ok = True
    finally:
        try:
            SIG['defer'] = True		# no signal cuts the cleanup short
        except Interrupted:
            pass
        clean = cleanup(T)
        published = False
        if ok and clean and SIG['got'] is None:
            try:
                os.chmod(P, 0o777 & ~um)	# made 0700 while private
                rename_noreplace(P, W)
                published = True
            except OSError as e:
                print('FAIL: publish %s as %s: %s' % (P, W, e), file=sys.stderr)
        if not published and P is not None and not drop_staging(P):
            clean = False
    if SIG['got'] is not None and not published:
        raise Interrupted(SIG['got'])
    need(clean, 'cleanup incomplete (see above); nothing was published')
    need(published, 'the checked pack was not published (see above)')
    print('pack %s: step %s, %s, marker %s, recovery_sha256 %s' % (W, a.step, variant, panic_reset, sha(out)))


def rename_noreplace(src, dst):
    """rename src to dst in one step; EEXIST if dst exists (renameat2
    RENAME_NOREPLACE: no window in which an existing dst is replaced)"""
    libc = ctypes.CDLL(None, use_errno=True)
    f = libc.renameat2
    f.argtypes = (ctypes.c_int, ctypes.c_char_p, ctypes.c_int, ctypes.c_char_p, ctypes.c_uint)
    AT_FDCWD, RENAME_NOREPLACE = -100, 1
    if f(AT_FDCWD, os.fsencode(str(src)), AT_FDCWD, os.fsencode(str(dst)), RENAME_NOREPLACE) != 0:
        e = ctypes.get_errno()
        raise OSError(e, os.strerror(e), str(dst))


def drop_staging(P):
    """remove the staging directory this run made (make_private): the two
    files this run wrote, then the directory itself (nothing recursive;
    anything else there fails)"""
    try:
        for x in ('recovery.img', 'manifest.json'):
            if os.path.lexists(P / x):
                os.unlink(P / x)
        os.rmdir(P)
    except OSError as e:
        print('FAIL: remove the staging directory %s: %s' % (P, e), file=sys.stderr)
        return False
    print('removed the unpublished pack %s' % P, file=sys.stderr)
    return True


def cleanup(T):
    """remove the private directory T this run made (make_private; the
    shim export, the blob copies, the loader build and its log are all in
    it; rmtree does not follow symlinks out of it). True if it is gone;
    else it is printed and kept."""
    if T is None:
        return True
    try:
        shutil.rmtree(T)
    except OSError as e:
        print('cleanup: %s' % e, file=sys.stderr)
    if os.path.lexists(T):
        print('FAIL: cleanup incomplete: %s left in place' % T, file=sys.stderr)
        return False
    return True


if __name__ == '__main__':
    try:
        if sys.argv[1:] == ['--check-tables']:
            check_tables()
            print('pack-panic.py: STEPS, VARIANTS and the pinned hashes agree with %s' % CHECKER)
        else:
            main()
    except (Failure, OSError, subprocess.SubprocessError) as e:
        sys.exit('FAIL: %s' % e)
    except Interrupted as e:
        print('FAIL: interrupted by signal %d; nothing was published' % e.args[0], file=sys.stderr)
        sys.exit(128 + e.args[0])
