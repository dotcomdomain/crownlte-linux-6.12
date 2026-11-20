#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Host tests of mm0a-dt-check.py: the DT checks on Sol's mutated DTBs (R2 S11, S14) and the
pack stage (R2 S10, R3 P2, R4 S15, S16, S19, S20).

  mm0a-dt-check-test.py --dtc <O>/scripts/dtc/dtc --i14check /mnt/ssd/int14-tools/i14check.py
      [--real-record <D>/record.json --real-image <O>/arch/arm64/boot/Image]
      [--real-pack <pack dir>] [--real-parent <parent recovery.img>] [--shim-src <shim-src>]

Synthetic pack cases build:
- an Image (arm64 header, the markers, an IKCONFIG block);
- a shim ELF laid out as the ROM-RAM shim's linker script (uniLoader.o: .text with a real
  arch_load_kernel that loads kernel_size/ramdisk_size from the .got with adrp + ldr, .kernel,
  .dtb, .ramdisk, .got; the kernel/dtb/ramdisk/kernel_size/ramdisk_size/arch_load_kernel/fdt_buf
  symbols) with its shim-out/.config;
- a parent recovery image and the recovery.img pack-rom-ram.py makes from it (parent header except
  kernel size and id, parent ramdisk/second/dt parts, zero padding, id = SHA1 of the parts);
- a record.
A positive case needs an approved guard, shim, ramdisk and parent: those are pinned *inside this
process* only; the tool itself has no override. The handoff model compiles the shim's libfdt
from --shim-src (default: the int16-sleepu-r12 pack's).

Real cases: the int16-sleepu-r12 pack (recovery.img, shim-out, shim-src) with the real parent:
every shim/parent/handoff check passes and the handoff FDT digest equals the one Sol computed
independently (c64bc54e...); the same bytes with arch_load_kernel's GOT copy length shortened
by 4096 (ELF and loader, id recomputed), or with kernel_addr zeroed and nonzero kernel padding,
FAIL. With --real-record, this build's record and Image in a synthetic pack FAIL only for the
missing approved guard and shim pin.
"""
import argparse, contextlib, gzip, hashlib, importlib.util, io, json, lzma, os, struct, sys, tempfile

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))
FX = os.path.join(HERE, "mm0a-fixtures")
P = "exynos9810-crownlte-romram-v23a-int16-mm0a"
R12 = "/mnt/ssd/host-builds/kernel-upgrade/rom-ram/pack-romram-int16-sleepu-r12"
PARENT = "/mnt/ssd/host-builds/kernel-upgrade/acpm-q-parent-delayed-ufs-recovery.img"
SOL_R12_HANDOFF = "c64bc54e354295e29089c149c4a140df0eb7a8465bbb21f3261e2c43ec35aec0"
sha = lambda b: hashlib.sha256(b).hexdigest()
SHIM_HEAD = None


def load():
    spec = importlib.util.spec_from_file_location("mm0a_dt_check", os.path.join(HERE, "mm0a-dt-check.py"))
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


BR0 = load().BR


def run(argv, pins=None):
    m = load()
    for k, v in (pins or {}).items():
        setattr(m.PP if hasattr(m.PP, k) else m.BR, k, dict(v))
    out = io.StringIO()
    sys.argv = ["mm0a-dt-check.py"] + argv
    with contextlib.redirect_stdout(out):
        rc = m.main()
    return rc, out.getvalue()


CONFIG = "\n".join(["CONFIG_IKCONFIG=y"] + list(BR0.REQUIRED_CONFIG)) + "\n"
SHIM_CFG = "CONFIG_FDT_BUF_SIZE=500000\nCONFIG_RAMDISK_ENTRY=0x84000000\nCONFIG_PAYLOAD_ENTRY=0x92000000\n" \
           "CONFIG_TEXT_BASE=0x87000000\nCONFIG_LIBFDT=y\n"
RAMDISK = b"\x1f\x8b\x08\x00" + b"initramfs" * 100


def image(markers=True, config=CONFIG, extra=b""):
    hdr = bytearray(64)
    hdr[0x38:0x3c] = b"ARM\x64"
    body = (BR0.SURVEY_MARKER.encode() + b"\0" + BR0.GUARD_MARKER.encode() + b"\0") if markers else b"x" * 60
    ik = b"IKCFG_ST" + gzip.compress(config.encode()) + b"IKCFG_ED"
    return bytes(hdr) + body + bytes(1000) + ik + bytes(1000) + extra


BASE = 0x87000000
al4k = lambda v: (v + 4095) // 4096 * 4096


def adrp(rd, pc, target):
    imm = (target >> 12) - (pc >> 12)
    return 0x90000000 | ((imm & 3) << 29) | (((imm >> 2) & 0x7ffff) << 5) | rd


def ldr(rt, rn, off):
    return 0xf9400000 | ((off // 8) << 10) | (rn << 5) | rt


def shim(img, dtb, ramdisk=RAMDISK, rodata=b"", sym=None, sec=None, got=None, fdt_buf=500000):
    """A synthetic uniLoader.o and its flat image (shim-src/arch/aarch64/linker.lds.S layout):
    .text (arch_load_kernel at +0x40: adrp/ldr of the kernel_size and ramdisk_size GOT slots,
    as the linked r12 code), .kernel/.dtb/.ramdisk 4 KiB aligned, rodata, .got. got overrides
    the GOT words; sym/sec override symbol values / section (addr, size)."""
    k0 = 0x1000
    d0 = al4k(k0 + len(img))
    r0 = al4k(d0 + len(dtb))
    g0 = (r0 + len(ramdisk) + len(rodata) + 7) // 8 * 8
    words = got if got is not None else [0, BASE + d0, len(ramdisk), len(img), 0]
    flat = bytearray(g0 + 8 * len(words))
    fn = BASE + 0x40
    lo = (BASE + g0) & 0xfff                # :got_lo12: of the GOT slots
    code = [adrp(0, fn, BASE + g0), ldr(1, 0, lo + 24), adrp(0, fn + 8, BASE + g0), ldr(2, 0, lo + 16), 0xd65f03c0]
    flat[0x40:0x40 + 4 * len(code)] = struct.pack("<%dI" % len(code), *code)
    flat[k0:k0 + len(img)] = img
    flat[d0:d0 + len(dtb)] = dtb
    flat[r0:r0 + len(ramdisk)] = ramdisk
    flat[r0 + len(ramdisk):r0 + len(ramdisk) + len(rodata)] = rodata
    flat[g0:] = struct.pack("<%dQ" % len(words), *words)
    flat = bytes(flat)
    secs = {".text": (BASE, 0x40 + 4 * len(code)), ".kernel": (BASE + k0, len(img)), ".dtb": (BASE + d0, len(dtb)),
            ".ramdisk": (BASE + r0, len(ramdisk)), ".got": (BASE + g0, 8 * len(words))}
    secs.update(sec or {})
    syms = {"kernel": BASE + k0, "dtb": BASE + d0, "ramdisk": BASE + r0, "kernel_size": len(img),
            "ramdisk_size": len(ramdisk), "arch_load_kernel": fn, "fdt_buf": BASE + len(flat) + 0x1000}
    syms.update(sym or {})
    sizes = {"arch_load_kernel": 4 * len(code), "fdt_buf": fdt_buf}
    names = [".text", ".kernel", ".dtb", ".ramdisk", ".got", ".symtab", ".strtab", ".shstrtab"]
    shstr = b"\0" + b"".join(n.encode() + b"\0" for n in names)
    noff = lambda n: shstr.index(n.encode() + b"\0")
    order = ["kernel", "dtb", "ramdisk", "kernel_size", "ramdisk_size", "arch_load_kernel", "fdt_buf"]
    strtab = b"\0" + b"".join(n.encode() + b"\0" for n in order)
    symtab = bytes(24)
    for n in order:
        ndx = {"kernel": 2, "dtb": 3, "ramdisk": 4, "arch_load_kernel": 1, "fdt_buf": 1}.get(n, 0xfff1)
        symtab += struct.pack("<IBBHQQ", strtab.index(n.encode() + b"\0"), 0x10, 0, ndx, syms[n], sizes.get(n, 0))
    data_off = 0x1000
    o_sym = data_off + len(flat)
    o_str = o_sym + len(symtab)
    o_shs = o_str + len(strtab)
    shoff = (o_shs + len(shstr) + 7) // 8 * 8
    sh = [bytes(64)]
    for n in names[:5]:
        a, s = secs[n]
        sh.append(struct.pack("<IIQQQQIIQQ", noff(n), 1, 6, a, data_off + a - BASE, s, 0, 0, 16, 0))
    sh.append(struct.pack("<IIQQQQIIQQ", noff(".symtab"), 2, 0, 0, o_sym, len(symtab), 7, 1, 8, 24))
    sh.append(struct.pack("<IIQQQQIIQQ", noff(".strtab"), 3, 0, 0, o_str, len(strtab), 0, 0, 1, 0))
    sh.append(struct.pack("<IIQQQQIIQQ", noff(".shstrtab"), 3, 0, 0, o_shs, len(shstr), 0, 0, 1, 0))
    ehdr = b"\x7fELF\x02\x01\x01" + bytes(9) + struct.pack(
        "<HHIQQQIHHHHHH", 2, 183, 1, BASE, 64, shoff, 0, 64, 56, 1, 64, len(sh), 8)
    phdr = struct.pack("<IIQQQQQQ", 1, 7, data_off, BASE, BASE, len(flat), len(flat) + 0x100000, 0x10000)
    elf = ehdr + phdr
    elf += bytes(data_off - len(elf)) + flat + symtab + strtab + shstr
    elf += bytes(shoff - len(elf)) + b"".join(sh)
    return elf, flat


PAGE = 2048
alp = lambda v: (v + PAGE - 1) // PAGE * PAGE


def boot_id(parts):
    d = hashlib.sha1()
    for n in ("kernel", "ramdisk", "second", "dt"):
        if n != "dt" or parts["dt"]:
            d.update(parts[n])
            d.update(struct.pack("<I", len(parts[n])))
    return d.digest() + bytes(12)


def make_parent(dt_part, size=2 << 20):
    """A parent recovery image: an old kernel, the 20-byte ramdisk part, the sboot dt part."""
    parts = {"kernel": b"K" * 5000, "ramdisk": b"r" * 20, "second": b"", "dt": dt_part}
    h = bytearray(PAGE)
    h[:8] = b"ANDROID!"
    struct.pack_into("<9I", h, 8, len(parts["kernel"]), 0x10008000, 20, 0x11000000, 0, 0, 0x10000100, PAGE,
                     len(dt_part))
    h[48:56] = b"RECOVERY"
    h[64:80] = b"console=null\0\0\0\0"
    h[576:608] = boot_id(parts)
    body = bytes(h) + b"".join(p + bytes(alp(len(p)) - len(p)) for n, p in parts.items()) + b"SEANDROIDENFORCE"
    return body + bytes(size - len(body))


def pack_like_packer(parent, loader, ks=None, bad_id=False, no_trailer=False, tail=b"", header=None, kpad=b""):
    """pack-rom-ram.py: the parent's header and parts, kernel part = loader, id recomputed."""
    al_ = alp
    lens = [struct.unpack_from("<I", parent, f)[0] for f in (8, 16, 24, 40)]
    pos, parts = PAGE, {}
    for n, ln in zip(("kernel", "ramdisk", "second", "dt"), lens):
        parts[n] = parent[pos:pos + ln]
        pos += al_(ln)
    parts["kernel"] = loader
    h = bytearray(parent[:PAGE])
    struct.pack_into("<I", h, 8, len(loader) if ks is None else ks)
    h[576:608] = bytes(32) if bad_id else boot_id(parts)
    for off, val in (header or {}).items():
        h[off:off + len(val)] = val
    body = bytearray(h)
    for n in ("kernel", "ramdisk", "second", "dt"):
        pad = bytearray(al_(len(parts[n])) - len(parts[n]))
        if n == "kernel" and kpad:
            pad[:len(kpad)] = kpad
        body += parts[n] + pad
    body += b"" if no_trailer else b"SEANDROIDENFORCE"
    body += tail
    return bytes(body) + bytes(max(0, len(parent) - len(body)))


def record(img, trial, ref, config=CONFIG, ramdisk=RAMDISK, **over):
    rec = {"tool": "mm0a-build-record", "tool_sha256": sha(open(os.path.join(HERE, "mm0a-build-record.py"), "rb").read()),
           "head": "test", "tracked_changes": [], "guard_commit": "testguard",
           "survey_driver_blob": sorted(BR0.PINNED_SURVEY_BLOBS)[0], "tree": "/t", "build_dir_source": "/t",
           "image_sha256": sha(img), "image_size": len(img), "ikconfig_sha256": sha(config.encode()),
           "config_sha256": sha(config.encode()), "trial_dtb_sha256": sha(trial), "ref_dtb_sha256": sha(ref),
           "ramdisk_sha256": sha(ramdisk), "ramdisk_size": len(ramdisk)}
    rec.update(over)
    return rec


def pin_transition(a, tmp, img, trial, ref, parent):
    """S21 regression: copy the tools, make a record with the copied recorder, check a pack whose
    loader is not pinned (exactly one FAIL: the shim pin), then add the loader pin to the copied
    pack policy by text, as a reviewed commit would, and check the same pack with the same record:
    PASS. Test-only pins (guard, ramdisk, parent, shim source) are written into the copies first."""
    import shutil, subprocess
    d = os.path.join(tmp, "s21-tools")
    os.makedirs(d, exist_ok=True)
    for n in ("mm0a-dt-check.py", "mm0a-build-record.py", "mm0a-pack-policy.py"):
        shutil.copy(os.path.join(HERE, n), d)
    elf, flat = shim(img, trial)
    sd = os.path.join(d, "shim-out")
    os.makedirs(sd, exist_ok=True)
    open(os.path.join(sd, "uniLoader.o"), "wb").write(elf)
    open(os.path.join(sd, ".config"), "w").write(SHIM_CFG)
    open(os.path.join(d, "recovery.img"), "wb").write(pack_like_packer(parent, flat))
    open(os.path.join(d, "parent.img"), "wb").write(parent)
    br = os.path.join(d, "mm0a-build-record.py")
    s = open(br).read()
    # test-only pins appended as assignments, so they win over an existing entry for the same key
    s += "\nPINNED_GUARDS[\"testguard\"] = GUARD_MARKER\nPINNED_RAMDISKS[%r] = (%d, \"test\")\n" % (
        sha(RAMDISK), len(RAMDISK))
    open(br, "w").write(s)
    pp = os.path.join(d, "mm0a-pack-policy.py")
    s = open(pp).read()
    s += "\nPINNED_SHIM_SOURCES[%r] = {\"config_sha256\": %r}\nPINNED_PARENTS[%r] = \"test parent\"\n" % (
        SHIM_HEAD, sha(SHIM_CFG.encode()), sha(parent))
    open(pp, "w").write(s)
    rec = record(img, trial, ref)
    rec["tool_sha256"] = sha(open(br, "rb").read())
    rp = os.path.join(d, "record.json")
    json.dump(rec, open(rp, "w"))
    rsha = sha(open(rp, "rb").read())
    for n, b in ((P + ".dtb", trial), (P + "-ref.dtb", ref)):
        open(os.path.join(d, n), "wb").write(b)
    argv = [sys.executable, os.path.join(d, "mm0a-dt-check.py"), "--i14check", a.i14check, "--dtc", a.dtc,
            "--trial", os.path.join(d, P + ".dtb"), "--ref", os.path.join(d, P + "-ref.dtb"), "--record", rp,
            "--recovery", os.path.join(d, "recovery.img"), "--shim-elf", os.path.join(sd, "uniLoader.o"),
            "--parent", os.path.join(d, "parent.img"), "--shim-src", a.shim_src]
    r1 = subprocess.run(argv, capture_output=True, text=True, timeout=600)
    f1 = [l for l in r1.stdout.splitlines() if l.startswith("FAIL")]
    s = open(pp).read()
    s += "PINNED_SHIMS[%r] = {\"elf\": %r, \"config\": %r}   # the reviewed loader, pinned after the record\n" % (
        sha(flat), sha(elf), sha(SHIM_CFG.encode()))
    open(pp, "w").write(s)
    r2 = subprocess.run(argv, capture_output=True, text=True, timeout=600)
    f2 = [l for l in r2.stdout.splitlines() if l.startswith("FAIL")]
    same = sha(open(rp, "rb").read()) == rsha
    out = "pre-pin: rc %d, FAIL lines %s\npost-pin: rc %d, FAIL lines %s\n%s\n" % (
        r1.returncode, f1, r2.returncode, f2, "same record" if same else "RECORD CHANGED")
    ok = (r1.returncode == 1 and len(f1) == 1 and f1[0].startswith("FAIL  shim pinned") and r2.returncode == 0
          and not f2 and same)
    return (0 if ok else 1), out + ("" if ok else r1.stdout[-3000:] + r2.stdout[-3000:])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dtc", required=True)
    ap.add_argument("--i14check", required=True)
    ap.add_argument("--real-record")
    ap.add_argument("--real-image")
    ap.add_argument("--real-pack", default=R12)
    ap.add_argument("--real-parent", default=PARENT)
    ap.add_argument("--shim-src", default=os.path.join(R12, "shim-src"))
    a = ap.parse_args()
    t = tempfile.TemporaryDirectory()
    f = lambda n: os.path.join(t.name, n)
    blobs = {}
    for n in (P, P + "-ref", "dt-empty-node", "broken-phy", "bad-reserve-offset"):
        blobs[n] = lzma.open(os.path.join(FX, n + ".dtb.xz")).read()
        open(f(n + ".dtb"), "wb").write(blobs[n])
    trial, ref = blobs[P], blobs[P + "-ref"]
    common = ["--i14check", a.i14check, "--dtc", a.dtc, "--ref", f(P + "-ref.dtb")]
    parent = make_parent(ref)
    open(f("parent.img"), "wb").write(parent)
    have_src = os.path.exists(os.path.join(a.shim_src, "lib", "libfdt", "fdt_rw.c"))
    global SHIM_HEAD
    try:
        SHIM_HEAD = __import__("subprocess").run(["git", "-C", a.shim_src, "rev-parse", "HEAD"], capture_output=True,
                                                 text=True, timeout=60).stdout.strip() or None
    except OSError:
        SHIM_HEAD = None
    cases = []

    def pack(name, img, dtb, rec, expect_rc, want, pins="all", trial_file=P + ".dtb", sk=None, rk=None,
             cfg=SHIM_CFG, mutate_par=None, pin_shim=True, rec_file=None):
        """sk: shim() overrides; rk: pack_like_packer() overrides. pins: "all" pins the test guard,
        ramdisk, parent and the shim as built; a dict replaces individual pin lists."""
        def go():
            elf, flat = shim(img, dtb, **(sk or {}))
            sd = os.path.join(t.name, name.replace(" ", "_").replace("/", "_") + "-shim-out")
            os.makedirs(sd, exist_ok=True)
            open(os.path.join(sd, "uniLoader.o"), "wb").write(elf)
            open(os.path.join(sd, ".config"), "w").write(cfg)
            kw = dict(rk or {})
            if callable(kw.get("loader")):
                flat = kw.pop("loader")(flat)
            par = mutate_par(parent) if mutate_par else parent
            open(f(name + ".parent"), "wb").write(par)
            open(f(name + ".img"), "wb").write(pack_like_packer(parent, flat, **kw))
            if rec_file is None:
                json.dump(rec, open(f(name + ".json"), "w"))
            pn = {"PINNED_GUARDS": {"testguard": BR0.GUARD_MARKER},
                  "PINNED_RAMDISKS": {sha(RAMDISK): (len(RAMDISK), "test")},
                  "PINNED_PARENTS": {sha(par): "test parent"},
                  "PINNED_SHIM_SOURCES": {SHIM_HEAD: {"config_sha256": sha(cfg.encode())}}}
            if pin_shim:
                pn["PINNED_SHIMS"] = {sha(shim(img, dtb, **(sk or {}))[1]): {"elf": sha(elf), "config": sha(cfg.encode())}}
            if isinstance(pins, dict):
                pn.update(pins)
            elif pins is None:
                pn = {}
            return run(common + ["--trial", f(trial_file), "--record", rec_file or f(name + ".json"),
                                 "--recovery", f(name + ".img"), "--shim-elf", os.path.join(sd, "uniLoader.o"),
                                 "--parent", f(name + ".parent"), "--shim-src", a.shim_src], pn)
        cases.append((name, expect_rc, want, go))

    img = image()
    R = record(img, trial, ref)
    if have_src:
        pack("pack: everything consistent, test pins in-process", img, trial, R, 0,
             ["mm0a-dt-check: PASS", "PASS  handoff FDT == embedded DTB + /chosen", "PASS  arch_load_kernel's GOT"])
    pack("pack: the real pin lists (no approved guard, shim or test ramdisk)", img, trial, R, 1,
         ["FAIL  guard commit testguard is a pinned approved guard", "FAIL  shim pinned"], pins=None)
    noguard = image(markers=False, extra=BR0.SURVEY_MARKER.encode())
    pack("pack: Sol binding-guardless (pre-guard commit e98ad47f0, survey string as guard marker)", noguard, trial,
         record(noguard, trial, ref, guard_commit="e98ad47f0"), 1,
         ["FAIL  guard commit e98ad47f0 is a pinned approved guard", "FAIL  extracted Image holds the guard marker"],
         pins={"PINNED_GUARDS": {}})
    pack("pack: Sol binding-negative (no guard marker in the Image even with a pinned guard)", noguard, trial,
         record(noguard, trial, ref), 1, ["FAIL  extracted Image holds the guard marker"])
    other = img[:-1] + b"\x01"
    pack("pack: the shim's Image differs from the record", other, trial, R, 1, ["FAIL  the shim's Image"])
    pack("pack: the shim's DTB differs (extra empty node)", img, blobs["dt-empty-node"], R, 1,
         ["FAIL  the shim's DTB == record", "FAIL  raw node set"])
    pack("pack: a second DTB in the loader (rodata)", img, trial, R, 1,
         ["FAIL  the only valid FDT in the loader outside the Image is the shim's"], sk={"rodata": trial})
    two = image(extra=bytes(0x38) + b"ARM\x64")
    pack("pack: a second arm64 Image header inside the Image", two, trial, record(two, trial, ref), 1,
         ["FAIL  the only arm64 Image header in recovery.img is the shim's"])
    pack("R3 P2: decoy Image at another offset (loader rodata)", img, trial, R, 1,
         ["FAIL  the only arm64 Image header in recovery.img is the shim's"], sk={"rodata": bytes(64) + img})
    pack("R3 P2: decoy Image after the boot parts (outside the loader)", img, trial, R, 1,
         ["FAIL  the only arm64 Image header in recovery.img is the shim's",
          "FAIL  SEANDROIDENFORCE right after the parts, zeros to the end"], rk={"tail": img})
    pack("R3 P2: record-matching decoy elsewhere, the shim loads another Image", other, trial, R, 1,
         ["FAIL  the only arm64 Image header in recovery.img is the shim's"], sk={"rodata": bytes(64) + img})
    pack("R3 P2: boot header kernel size points past EOF", img, trial, R, 1, ["FAIL  boot parts"], rk={"ks": 1 << 30})
    pack("R3 P2: shim kernel_size runs past the flat image", img, trial, R, 1,
         ["FAIL  every shim region inside the flat image"],
         sk={"sym": {"kernel_size": 1 << 28}, "sec": {".kernel": (BASE + 4096, 1 << 28)}})
    pack("R3 P2: overlapping regions (.dtb inside .kernel)", img, trial, R, 1, ["FAIL  shim regions do not overlap"],
         sk={"sym": {"dtb": BASE + 4096 + 64}, "sec": {".dtb": (BASE + 4096 + 64, len(trial))}})
    pack("R3 P2: symbol disagrees with its section", img, trial, R, 1, ["FAIL  symbols == their sections"],
         sk={"sym": {"kernel_size": len(img) - 8}})
    pack("R3 P2: loader in recovery.img is not the shim ELF's flat image", img, trial, R, 1,
         ["FAIL  boot kernel part"], rk={"loader": lambda fl: fl[:-9] + bytes([fl[-9] ^ 1]) + fl[-8:]})
    pack("R3 P2: boot header id is not the SHA1 of the parts", img, trial, R, 1, ["FAIL  boot header id"],
         rk={"bad_id": True})
    pack("R3 P2: no SEANDROIDENFORCE after the parts", img, trial, R, 1, ["FAIL  SEANDROIDENFORCE"],
         rk={"no_trailer": True})
    pack("R3 P2: the shim's dtb region is larger than its FDT", img, trial + bytes(64), R, 1,
         ["FAIL  the shim's dtb region is one FDT of exactly its size"])
    # R4 S15: pinned shim; the linked copy lengths agree with the ELF metadata
    pack("R4 S15: shim not pinned", img, trial, R, 1, ["FAIL  shim pinned"], pin_shim=False)
    pack("R4 S15: GOT copy length 1000 bytes short (ELF and loader agree, shim pinned to it)", img, trial, R, 1,
         ["FAIL  every GOT word is 0 or a linker symbol value", "FAIL  arch_load_kernel's GOT copy-length operands"],
         sk={"got": [0, 0, len(RAMDISK), len(img) - 1000, 0]})
    pack("R4 S15: GOT copy length swapped to another symbol's value", img, trial, R, 1,
         ["FAIL  arch_load_kernel's GOT copy-length operands"], sk={"got": [0, 0, len(RAMDISK), len(RAMDISK), 0]})
    # R4 S16: ramdisk binding and the handoff FDT
    pack("R4 S16: the shim's ramdisk is not a pinned one", img, trial, R, 1, ["FAIL  the shim's ramdisk"],
         pins={"PINNED_RAMDISKS": {}})
    pack("R4 S16: the record names another ramdisk", img, trial, record(img, trial, ref, ramdisk=b"other"), 1,
         ["FAIL  the shim's ramdisk == the record's ramdisk"])
    if have_src:
        pack("R4 S16: fdt_buf too small for the patched FDT", img, trial, R, 1,
             ["FAIL  handoff model (shim libfdt)"], sk={"fdt_buf": 4096},
             cfg=SHIM_CFG.replace("500000", "4096"))
    pack("R4 S16: shim .config FDT_BUF_SIZE differs from the linked fdt_buf", img, trial, R, 1,
         ["FAIL  fdt_buf (500000 bytes in the ELF) == CONFIG_FDT_BUF_SIZE 400000"],
         cfg=SHIM_CFG.replace("500000", "400000"))
    # R4 S20: parent header and parts
    pack("R4 S20: kernel_addr zeroed in the header", img, trial, R, 1, ["FAIL  header: only the kernel size and the id"],
         rk={"header": {12: bytes(4)}})
    pack("R4 S20: nonzero kernel part padding", img, trial, R, 1, ["FAIL  kernel part padding is zero"],
         rk={"kpad": b"\x01"})
    pack("R4 S20: parent not pinned", img, trial, R, 1, ["FAIL  parent"], pins={"PINNED_PARENTS": {}})
    pack("R4 S20: dt part differs from the parent's", img, trial, R, 1,
         ["FAIL  boot dt part identical to the parent's"],
         mutate_par=lambda p_: p_[:PAGE + alp(5000) + alp(20) + 100] + b"\xff" + p_[PAGE + alp(5000) + alp(20) + 101:])
    # R4 S19: record field types (Sol's probe-record.json shape), no exception
    pack("R4 S19: guard_commit is a list", img, trial, record(img, trial, ref, guard_commit=[]), 1,
         ["FAIL  record field types (guard_commit is list)"])
    pack("R4 S19: image_size is a string", img, trial, record(img, trial, ref, image_size="12"), 1,
         ["FAIL  record field types (image_size is str)"])
    cases.append(("R4 S19: missing shim ELF and recovery.img: a controlled FAIL, no traceback", 1,
                  ["FAIL  pack input unreadable"],
                  lambda: (json.dump(R, open(f("missing.json"), "w")),
                           run(common + ["--trial", f(P + ".dtb"), "--record", f("missing.json"),
                                         "--recovery", f("no-such.img"), "--shim-elf", f("no-such.o"),
                                         "--parent", f("parent.img")]))[1]))
    # S25: an unparsable shim config is a controlled FAIL; with an unpinned config no handoff model runs
    bad_cfg = SHIM_CFG.replace("CONFIG_FDT_BUF_SIZE=500000", "CONFIG_FDT_BUF_SIZE=invalid")
    if have_src:
        pack("S25: CONFIG_FDT_BUF_SIZE=invalid, config pinned: unparsable, no traceback", img, trial, R, 1,
             ["FAIL  shim config unparsable"], cfg=bad_cfg, pin_shim=False)
    pack("S25: CONFIG_FDT_BUF_SIZE=invalid, config not pinned: handoff validation stops", img, trial, R, 1,
         ["FAIL  shim config", "NOTE  handoff FDT not computed"], cfg=bad_cfg,
         pins={"PINNED_SHIM_SOURCES": {SHIM_HEAD: {"config_sha256": "0" * 64}}})
    if have_src:
        cases.append(("S21: adding the loader pin after the record: same record, pre-pin FAIL -> post-pin PASS", 0,
                      ["pre-pin: rc 1, FAIL lines ['FAIL  shim pinned", "post-pin: rc 0", "same record"],
                      lambda: pin_transition(a, t.name, img, trial, ref, parent)))
    pack("pack: Image config lacks the survey option", image(config=CONFIG.replace(
        "CONFIG_EXYNOS9810_PD_SURVEY=y", "# CONFIG_EXYNOS9810_PD_SURVEY is not set")), trial,
         record(image(config=CONFIG.replace("CONFIG_EXYNOS9810_PD_SURVEY=y", "# CONFIG_EXYNOS9810_PD_SURVEY is not set")),
                trial, ref, config=CONFIG.replace("CONFIG_EXYNOS9810_PD_SURVEY=y",
                                                  "# CONFIG_EXYNOS9810_PD_SURVEY is not set")), 1,
         ["FAIL  extracted Image config: CONFIG_EXYNOS9810_PD_SURVEY=y"])
    pack("pack: record config differs from the Image's", img, trial, record(img, trial, ref, config_sha256="0" * 64), 1,
         ["FAIL  Image's embedded config == build .config"])
    pack("pack: record from another tool version", img, trial, record(img, trial, ref, tool_sha256="0" * 64), 1,
         ["FAIL  record made by this tree's mm0a-build-record.py"])
    pack("pack: tree had tracked changes", img, trial, record(img, trial, ref, tracked_changes=[" M x.c"]), 1,
         ["FAIL  tree had no tracked changes"])
    pack("pack: unpinned survey driver blob", img, trial, record(img, trial, ref, survey_driver_blob="0" * 40), 1,
         ["FAIL  survey driver blob"])
    bphy = blobs["broken-phy"]
    pack("pack: consistent record, but the packed DTB has the broken PHY phandle (Sol S11)", img, bphy,
         record(img, bphy, ref), 1, ["FAIL  every common-node property byte-identical except /model"],
         trial_file="broken-phy.dtb")

    def dt(name, trial_file, want, extra=()):
        cases.append((name, 1, want, lambda: run(common + ["--trial", f(trial_file)] + list(extra))))
    dt("DT: Sol broken-phy.dtb (only the PHY phandle changed)", "broken-phy.dtb",
       ["differ ['/soc@0/phy@11100000:phandle']"])
    dt("DT: Sol bad-reserve-offset.dtb (no hang)", "bad-reserve-offset.dtb", ["FAIL  malformed DTB"])
    dt("DT: Sol R1 dt-empty-node.dtb", "dt-empty-node.dtb", ["FAIL  raw node set"])
    open(f("dtc-fails"), "w").write("#!/bin/sh\nexit 3\n")
    os.chmod(f("dtc-fails"), 0o755)
    cases.append(("R4 S19: dtc fails: a controlled FAIL, no traceback", 1, ["FAIL  dtc (tree compare) failed"],
                  lambda: run(["--i14check", a.i14check, "--dtc", f("dtc-fails"), "--ref", f(P + "-ref.dtb"),
                               "--trial", f(P + ".dtb")])))
    cases.append(("DT: genuine trial DTB, build stage only", 3, ["mm0a-dt-check: PARTIAL"],
                  lambda: run(common + ["--trial", f(P + ".dtb")])))

    real_ok = all(os.path.exists(x) for x in (os.path.join(a.real_pack, "recovery.img"), a.real_parent,
                                              os.path.join(a.real_pack, "shim-out", "uniLoader.o")))

    def real_view(mut=None):
        """shim view + parent + handoff on the real pack bytes (mut: (recovery, elf) -> (recovery, elf))."""
        m = load()
        r = open(os.path.join(a.real_pack, "recovery.img"), "rb").read()
        elf = open(os.path.join(a.real_pack, "shim-out", "uniLoader.o"), "rb").read()
        if mut:
            r, elf = mut(r, elf)
        out = io.StringIO()
        with contextlib.redirect_stdout(out), tempfile.TemporaryDirectory() as tt:
            sv = m.shim_view(r, elf)
            m.parent_check(r, open(a.real_parent, "rb").read())
            cfgb = open(os.path.join(a.real_pack, "shim-out", ".config"), "rb").read()
            src_ok = m.check_shim_source(os.path.join(a.real_pack, "shim-src"), sha(cfgb))
            if sv is not None:
                m.check_ramdisk(sv, None)
                if src_ok:
                    m.check_handoff(sv, cfgb, os.path.join(a.real_pack, "shim-src"), tt)
        man = json.load(open(os.path.join(a.real_pack, "manifest.json")))
        o = out.getvalue()
        same = sv is not None and sha(sv["image"]) == man["Image_sha256"] and sha(sv["dtb"]) == man["dtb_sha256"]
        return m.bad, same, o + "\nbad %d, Image/DTB == manifest %s\n" % (m.bad, same)

    def got_short(r, elf):
        """Sol R4 S15 repro: shorten the kernel_size GOT word by 4096 in the ELF and in the loader,
        recompute the boot id."""
        info = load().parse_shim_elf(elf)
        ga, gs = info["named"][".got"]
        ks = info["syms"]["kernel_size"][0]
        off = ga - info["base"] + list(struct.unpack_from("<%dQ" % (gs // 8), info["flat"], ga - info["base"])).index(ks) * 8
        new = struct.pack("<Q", ks - 4096)
        e = bytearray(elf)
        eoff = elf.index(info["flat"][:4096]) + off
        e[eoff:eoff + 8] = new
        rr = bytearray(r)
        rr[PAGE + off:PAGE + off + 8] = new
        ksz, rs, ss, ds = (struct.unpack_from("<I", rr, x)[0] for x in (8, 16, 24, 40))
        parts, pos = {}, PAGE
        for n, ln in zip(("kernel", "ramdisk", "second", "dt"), (ksz, rs, ss, ds)):
            parts[n] = bytes(rr[pos:pos + ln])
            pos += alp(ln)
        rr[576:608] = boot_id(parts)
        return bytes(rr), bytes(e)

    def addr_pad(r, elf):
        """Sol R4 S20 repro: kernel_addr zeroed and nonzero kernel page padding (id unchanged:
        neither is hashed)."""
        rr = bytearray(r)
        rr[12:16] = bytes(4)
        ks = struct.unpack_from("<I", rr, 8)[0]
        rr[PAGE + ks] = 0x5a
        return bytes(rr), elf

    if real_ok:
        cases.append(("R4: real r12 pack: shim, GOT, parent and handoff checks pass; Image/DTB == manifest", 0,
                      ["PASS  arch_load_kernel's GOT copy-length operands", "handoff FDT   " + SOL_R12_HANDOFF,
                       "PASS  shim source commit bbea9590", "PASS  shim config f2b33db7002e1ec2 is the pinned",
                       "PASS  header: only the kernel size and the id", "Image/DTB == manifest True"],
                      lambda: (lambda b, s_, o: (0 if b == 0 and s_ else 1, o))(*real_view())))
        cases.append(("R4 S15: real r12 with the GOT copy length 4096 short (Sol's repro)", 1,
                      ["FAIL  every GOT word is 0 or a linker symbol value",
                       "FAIL  arch_load_kernel's GOT copy-length operands"],
                      lambda: (lambda b, s_, o: (1 if b else 0, o))(*real_view(got_short))))
        cases.append(("R4 S20: real r12 with kernel_addr zeroed and nonzero kernel padding (Sol's repro)", 1,
                      ["FAIL  header: only the kernel size and the id", "FAIL  kernel part padding is zero"],
                      lambda: (lambda b, s_, o: (1 if b else 0, o))(*real_view(addr_pad))))
    else:
        print("skip  real r12 pack / parent not present")

    if a.real_record and a.real_image and have_src:
        def real():
            rec = json.load(open(a.real_record))
            rimg = open(a.real_image, "rb").read()
            d = os.path.dirname(a.real_record)
            rt = open(os.path.join(d, rec["trial_dtb"]), "rb").read()
            rr = open(os.path.join(d, rec["ref_dtb"]), "rb").read()
            rd = open(BR0.RAMDISK_DEFAULT, "rb").read() if os.path.exists(BR0.RAMDISK_DEFAULT) else RAMDISK
            elf, flat = shim(rimg, rt, ramdisk=rd)
            sd = f("real-shim-out")
            os.makedirs(sd, exist_ok=True)
            open(os.path.join(sd, "uniLoader.o"), "wb").write(elf)
            rcfg = os.path.join(a.real_pack, "shim-out", ".config")
            open(os.path.join(sd, ".config"), "w").write(open(rcfg).read() if os.path.exists(rcfg) else SHIM_CFG)
            par = make_parent(rr, size=alp(len(flat)) + (4 << 20))
            open(f("real.parent"), "wb").write(par)
            open(f("real.img"), "wb").write(pack_like_packer(par, flat))
            rc, out = run(["--i14check", a.i14check, "--dtc", a.dtc, "--ref", os.path.join(d, rec["ref_dtb"]),
                           "--trial", os.path.join(d, rec["trial_dtb"]), "--record", a.real_record,
                           "--recovery", f("real.img"), "--shim-elf", os.path.join(sd, "uniLoader.o"),
                           "--parent", f("real.parent"), "--shim-src", a.shim_src],
                          {"PINNED_PARENTS": {sha(par): "synthetic parent"}})
            fails = [l for l in out.splitlines() if l.startswith("FAIL")]
            allowed = ["FAIL  shim pinned"]
            if rec["guard_commit"] not in BR0.PINNED_GUARDS:   # a tree without the approved guard
                allowed += ["FAIL  guard commit None is a pinned approved guard",
                            "FAIL  extracted Image holds the guard marker"]
            if rec["tracked_changes"]:      # a record made from a dirty tree (during development)
                allowed.append("FAIL  tree had no tracked changes")
                out += "\nnote: the record was made with tracked changes; that FAIL is expected here\n"
            extra = [l for l in fails if not l.startswith(tuple(allowed))]
            return (rc if not extra and len(fails) == len(allowed) else 99), out
        cases.append(("pack: the real build's record and Image (fails only for the shim pin%s)"
                      % ("" if json.load(open(a.real_record))["guard_commit"] in BR0.PINNED_GUARDS
                         else " and the missing guard"), 1,
                      ["PASS  the shim's ramdisk == the record's ramdisk", "PASS  shim source commit"], real))

    bad = 0
    for name, exp, want, go in cases:
        rc, out = go()
        miss = [w for w in want if w not in out]
        ok = rc == exp and not miss
        print("%s  %-96s rc=%d" % ("ok  " if ok else "BAD ", name, rc))
        if not ok:
            print("      want rc %d, missing %s\n      %s" % (exp, miss, out.replace("\n", "\n      ")))
        bad += not ok
    print("mm0a-dt-check-test: %d cases, %d bad: %s" % (len(cases), bad, "PASS" if not bad else "FAIL"))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
