#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""MM0a DT and pack check (mm0a brief section 6; fix rounds 1 and 2).

Build stage (DTBs only; ends in PARTIAL):
  mm0a-dt-check.py --trial T.dtb --ref R.dtb --i14check /mnt/ssd/int14-tools/i14check.py \\
      --dtc <O>/scripts/dtc/dtc [--config <O>/.config] [--dts-dir <tree>/arch/arm64/boot/dts/exynos]
Pack stage (the only way to PASS):
      ... --record <D>/record.json --recovery <pack>/recovery.img --shim-elf <pack>/shim-out/uniLoader.o
          --parent <packer parent recovery.img> [--shim-src <pack>/shim-src]
  (T and R are then the DTBs mm0a-build-record.py wrote to <D>.)

DT checks (on a bounded raw FDT parse; a malformed DTB is a FAIL, never a hang):
- the node set is the reference's plus exactly /pd-survey; every property of every common
  node is byte-identical (only the root /model may differ); the memory reservation block
  is identical (S11);
- the phandle-aware tree() diff of i14check.py shows only /pd-survey's six properties;
- /model is the brief's string; /pd-survey has exactly its six properties and its PMU
  phandle resolves to /soc@0/system-controller@14060000 with the right compatible and
  reg and no clocks/resets/hwlocks/power-domains;
- the UFS node has crownlte,read-only-diagnostic; no ref_clk / ref-clk-freq string.
Pack checks (S10), against the build record (mm0a-build-record.py) and the recovery.img:
- the record comes from this tree's mm0a-build-record.py (tool sha256); its guard commit
  is in PINNED_GUARDS and its survey driver blob in PINNED_SURVEY_BLOBS (pinned in that
  file, changed only by commit, no command-line override); no tracked changes; the build
  dir's source is the tree; the Image's embedded config equals the build .config;
- from recovery.img, the way sboot and the shim read it (fix round 3 P2): the boot header
  (page 2048, every part inside the file, id == SHA1 of the parts, SEANDROIDENFORCE then
  zeros, as pack-rom-ram.py writes it); the kernel part byte-identical to the shim ELF's
  flat image; the Image and DTB taken at the shim's own linker symbols (kernel/kernel_size,
  dtb, ramdisk/ramdisk_size), every region inside the image and none overlapping; no other
  arm64 Image header anywhere in recovery.img and no other valid FDT in the loader outside
  the Image. That Image must have the record's sha256, its embedded config the record's
  and the required options, the pinned guard and survey markers; that DTB the record's
  trial DTB sha256, and it is the one the DT checks compare.
- fix round 4: the shim is a pinned reviewed build (flat image, uniLoader.o, .config: S15) and
  arch_load_kernel's GOT copy-length operands equal the ELF's kernel_size/ramdisk_size; the
  recovery.img keeps the pinned parent's header and parts, zero padding (S20); the shim's
  ramdisk is a pinned one (build-60) equal to the record's, and the handoff FDT the shim builds
  (its libfdt: embedded DTB + /chosen linux,initrd-start/-end) is computed, reported and checked
  (S16); record field types are validated and dtc runs under a timeout (S19).
Last line: PASS (exit 0), PARTIAL (exit 3: no failure, pack checks not run) or FAIL (n) (exit 1).
"""
import argparse, glob, hashlib, importlib.util, json, os, struct, subprocess, sys, tempfile

sys.dont_write_bytecode = True

MODEL = ("Samsung Note9 ROM-in-RAM v23a integration 16 trial mm0a (int14 r6 trial + "
         "read-only PMU power-domain survey; all owner gates as int14 r6 trial)")
PMU_PATH = "/soc@0/system-controller@14060000"
SURVEY_TREE = {
    "/pd-survey/compatible": '"crownlte,exynos9810-pd-survey"',
    "/pd-survey/samsung,pmu-syscon": "<%s>" % PMU_PATH,
    "/pd-survey/crownlte,survey-first-ms": "<0x3a98>",
    "/pd-survey/crownlte,survey-period-ms": "<0x3a98>",
    "/pd-survey/crownlte,survey-count": "<0x08>",
    "/pd-survey/status": '"okay"',
}
SURVEY_PROPS = sorted(k.rsplit("/", 1)[1] for k in SURVEY_TREE)
FDT_MAX = 2 << 20
DTC_TIMEOUT = int(os.environ.get("MM0A_DTC_TIMEOUT", "120"))
HERE = os.path.dirname(os.path.abspath(__file__))
BR_PATH = os.path.join(HERE, "mm0a-build-record.py")
_spec = importlib.util.spec_from_file_location("mm0a_build_record", BR_PATH)
BR = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(BR)
# pack-time pins (final fix round S21): not part of the build record, reported with every pack check
PP_PATH = os.path.join(HERE, "mm0a-pack-policy.py")
_spec = importlib.util.spec_from_file_location("mm0a_pack_policy", PP_PATH)
PP = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(PP)

bad = 0


def report(ok, what):
    global bad
    print("%s  %s" % ("PASS" if ok else "FAIL", what))
    bad += not ok
    return ok


def sha(b):
    return hashlib.sha256(b).hexdigest()


class DTBError(Exception):
    pass


def fdt_bytes(d):
    """Bounded raw FDT parse (S14): every offset and length checked against the declared
    and actual sizes. Returns ({path: {prop: bytes}}, {phandle: path}, memreserve bytes)."""
    if len(d) < 40:
        raise DTBError("shorter than an FDT header")
    magic, tot, off_st, off_str, off_rsv, ver, _lcv, _cpu, sz_str, sz_st = struct.unpack(">10I", d[:40])
    if magic != 0xd00dfeed:
        raise DTBError("bad magic")
    if not 40 <= tot <= len(d) or ver < 17:
        raise DTBError("totalsize %d (file %d) or version %d" % (tot, len(d), ver))
    if not (40 <= off_rsv and off_rsv % 8 == 0 and off_rsv + 16 <= tot and off_st % 4 == 0
            and off_st >= 40 and off_st + sz_st <= tot and off_str >= 40 and off_str + sz_str <= tot):
        raise DTBError("block offsets/sizes outside the blob")
    rsv, p, limit = b"", off_rsv, (off_st if off_st > off_rsv else tot)
    for _ in range(4096):
        if p + 16 > limit:
            raise DTBError("memory reservation block not terminated")
        ent = d[p:p + 16]
        rsv += ent
        p += 16
        if ent == b"\0" * 16:
            break
    else:
        raise DTBError("memory reservation block too long")

    def string(o):
        if o >= sz_str:
            raise DTBError("property name offset outside the strings block")
        e = d.find(b"\0", off_str + o, off_str + sz_str)
        if e < 0:
            raise DTBError("unterminated property name")
        return d[off_str + o:e].decode("ascii", "replace")

    end, p, stack, nodes, ph = off_st + sz_st, off_st, [], {}, {}
    while True:
        if p + 4 > end:
            raise DTBError("structure block ends without FDT_END")
        tok, = struct.unpack(">I", d[p:p + 4])
        p += 4
        if tok == 1:
            e = d.find(b"\0", p, end)
            if e < 0 or len(stack) > 64:
                raise DTBError("bad node name or nesting")
            stack.append(d[p:e].decode("ascii", "replace"))
            p = (e + 4) & ~3
            path = "/" + "/".join(stack[1:])
            if path in nodes:
                raise DTBError("duplicate node %s" % path)
            nodes[path] = {}
        elif tok == 2:
            if not stack:
                raise DTBError("FDT_END_NODE without a node")
            stack.pop()
        elif tok == 3:
            if not stack or p + 8 > end:
                raise DTBError("property outside a node")
            ln, no = struct.unpack(">II", d[p:p + 8])
            p += 8
            if p + ln > end:
                raise DTBError("property value outside the structure block")
            cur = "/" + "/".join(stack[1:])
            name = string(no)
            nodes[cur][name] = d[p:p + ln]
            if name == "phandle" and ln == 4:
                ph[struct.unpack(">I", d[p:p + 4])[0]] = cur
            p = (p + ln + 3) & ~3
        elif tok == 4:
            continue
        elif tok == 9:
            if stack:
                raise DTBError("FDT_END inside a node")
            break
        else:
            raise DTBError("bad token %d" % tok)
    if "/" not in nodes:
        raise DTBError("no root node")
    return nodes, ph, rsv


def strs(v):
    return v.rstrip(b"\0").decode("ascii", "replace").split("\0") if v is not None else None


def find_all(buf, needle, lo=0, hi=None, cap=4096):
    out, i = [], buf.find(needle, lo, hi)
    while i >= 0 and len(out) < cap:
        out.append(i)
        i = buf.find(needle, i + 1, hi)
    return out


SHIM_SYMS = ("kernel", "dtb", "ramdisk", "kernel_size", "ramdisk_size", "arch_load_kernel", "fdt_buf")
SHIM_SECTIONS = (".text", ".kernel", ".dtb", ".ramdisk", ".got")
BOOT_PAGE = 2048
ARM64_MAGIC = b"ARM\x64"
SHIM_CONFIG = ("CONFIG_FDT_BUF_SIZE", "CONFIG_RAMDISK_ENTRY", "CONFIG_PAYLOAD_ENTRY", "CONFIG_TEXT_BASE")


class ShimError(Exception):
    pass


def parse_shim_elf(e):
    """The ROM-RAM shim's own view (fix round 3 P2): uniLoader.o, the ELF the flat loader is
    objcopied from (pack-rom-ram.py puts shim-out/uniLoader in the boot kernel part). Its
    _start takes the `kernel`, `dtb` and `ramdisk` section-start symbols (adrp/add) and
    arch_load_kernel() copies `kernel_size`/`ramdisk_size` bytes, absolute linker symbols
    loaded through the GOT (shim-src/arch/aarch64/start.S, load-kernel.c, linker.lds.S).
    Bounded parse; returns a dict: flat image, base, sections {name: (addr, size)}, the shim
    symbols {name: (value, size, shndx)}, and the set of every symbol value."""
    if len(e) < 64 or e[:4] != b"\x7fELF" or e[4] != 2 or e[5] != 1:
        raise ShimError("not a little-endian ELF64")
    (_etype, mach, _v, _entry, phoff, shoff, _fl, _eh, phes, phn, shes, shn, shstr) = \
        struct.unpack_from("<HHIQQQIHHHHHH", e, 16)
    if mach != 183 or phes != 56 or shes != 64 or phn > 16 or shn > 256 or shstr >= shn:
        raise ShimError("not an AArch64 shim ELF (machine %d)" % mach)
    if phoff + phn * 56 > len(e) or shoff + shn * 64 > len(e):
        raise ShimError("program/section header table outside the file")
    loads = []
    for i in range(phn):
        pt, _f, off, va, _pa, fsz, _msz, _al = struct.unpack_from("<IIQQQQQQ", e, phoff + i * 56)
        if pt == 1 and fsz:
            loads.append((off, va, fsz))
    if len(loads) != 1:
        raise ShimError("%d file-backed PT_LOAD segments, expected 1" % len(loads))
    off, base, fsz = loads[0]
    if off + fsz > len(e):
        raise ShimError("PT_LOAD outside the file")
    secs = [struct.unpack_from("<IIQQQQIIQQ", e, shoff + i * 64) for i in range(shn)]
    so, ss = secs[shstr][4], secs[shstr][5]
    if so + ss > len(e):
        raise ShimError("section name table outside the file")

    def name(tab_off, tab_size, o):
        if o >= tab_size:
            raise ShimError("name offset outside its table")
        z = e.find(b"\0", tab_off + o, tab_off + tab_size)
        if z < 0:
            raise ShimError("unterminated name")
        return e[tab_off + o:z].decode("ascii", "replace")

    named, symtab = {}, None
    for s in secs:
        n = name(so, ss, s[0])
        if n in SHIM_SECTIONS:
            if n in named:
                raise ShimError("section %s twice" % n)
            named[n] = (s[3], s[5])                     # (addr, size)
        if s[1] == 2:                                   # SHT_SYMTAB
            if symtab is not None:
                raise ShimError("two symbol tables")
            symtab = s
    if symtab is None or set(named) != set(SHIM_SECTIONS):
        raise ShimError("missing sections or symbol table (have %s)" % sorted(named))
    if symtab[9] != 24 or symtab[4] + symtab[5] > len(e) or symtab[6] >= shn or symtab[5] // 24 > 200000:
        raise ShimError("bad symbol table")
    st = secs[symtab[6]]
    if st[4] + st[5] > len(e):
        raise ShimError("symbol string table outside the file")
    syms, values = {}, set()
    for i in range(symtab[5] // 24):
        nm, _info, _o, shndx, val, sz = struct.unpack_from("<IBBHQQ", e, symtab[4] + i * 24)
        n = name(st[4], st[5], nm) if nm else ""
        if n:
            values.add(val)
        if n in SHIM_SYMS:
            if n in syms:
                raise ShimError("symbol %s twice" % n)
            syms[n] = (val, sz, shndx)
    if set(syms) != set(SHIM_SYMS):
        raise ShimError("missing shim symbols (have %s)" % sorted(syms))
    return {"flat": e[off:off + fsz], "base": base, "named": named, "syms": syms, "values": values}


def got_loads(flat, base, named, fn):
    """R4 S15: the GOT slots the linked function `fn` = (addr, size) reads with the
    adrp + ldr (64-bit, unsigned offset) pairs of AArch64 GOT access; [(pc, slot, value)]."""
    a, n = fn
    ga, gs = named[".got"]
    if not (base <= a and a + n <= base + len(flat) and base <= ga and ga + gs <= base + len(flat) and n <= 65536):
        raise ShimError("function or .got outside the flat image")
    regs, out = {}, []
    for i in range(0, n - n % 4, 4):
        pc = a + i
        ins, = struct.unpack_from("<I", flat, pc - base)
        if ins & 0x9f000000 == 0x90000000:                      # ADRP
            imm = (((ins >> 5) & 0x7ffff) << 2) | ((ins >> 29) & 3)
            if imm & (1 << 20):
                imm -= 1 << 21
            regs[ins & 31] = (pc & ~0xfff) + (imm << 12)
        elif ins & 0xffc00000 == 0xf9400000:                    # LDR Xt, [Xn, #imm*8]
            rn = (ins >> 5) & 31
            if rn in regs:
                slot = regs[rn] + ((ins >> 10) & 0xfff) * 8
                if ga <= slot and slot + 8 <= ga + gs:
                    out.append((pc, slot, struct.unpack_from("<Q", flat, slot - base)[0]))
            regs.pop(ins & 31, None)
        elif ins & 0x1f000000 == 0x11000000 or ins & 0x7f800000 == 0x52800000:
            regs.pop(ins & 31, None)                            # ADD/MOV immediates overwrite Rd
    return out


def shim_view(r, elf):
    """Parse recovery.img as sboot and the shim do. Returns a dict (image, dtb, ramdisk, shim info)
    or None; every check is reported."""
    if not report(len(r) >= BOOT_PAGE and r[:8] == b"ANDROID!", "recovery.img is an Android boot image"):
        return None
    ks, _ka, rs, _ra, ss, _sa, _ta, page, ds = struct.unpack_from("<9I", r, 8)
    if not report(page == BOOT_PAGE and ks > 0, "boot header: page %d (the packer's %d), kernel part %d bytes"
                  % (page, BOOT_PAGE, ks)):
        return None
    al = lambda v: (v + page - 1) // page * page
    end = page + al(ks) + al(rs) + al(ss) + al(ds)
    if not report(end + 16 <= len(r), "boot parts (kernel %d, ramdisk %d, second %d, dt %d) end at %d, inside "
                  "the %d-byte image" % (ks, rs, ss, ds, end, len(r))):
        return None
    parts, pos = {}, page
    for n, ln in (("kernel", ks), ("ramdisk", rs), ("second", ss), ("dt", ds)):
        parts[n] = r[pos:pos + ln]
        pos += al(ln)
    h = hashlib.sha1()
    for n in ("kernel", "ramdisk", "second", "dt"):
        if n != "dt" or ds:
            h.update(parts[n])
            h.update(struct.pack("<I", len(parts[n])))
    report(r[576:608] == h.digest() + bytes(12), "boot header id == SHA1 of the parts (as the packer sets it)")
    report(r[end:end + 16] == b"SEANDROIDENFORCE" and not any(r[end + 16:]),
           "SEANDROIDENFORCE right after the parts, zeros to the end")
    L = parts["kernel"]
    try:
        info = parse_shim_elf(elf)
    except (ShimError, struct.error) as x:
        report(False, "shim ELF: %s" % x)
        return None
    flat, base, named, S = info["flat"], info["base"], info["named"], info["syms"]
    val = {k: v[0] for k, v in S.items()}
    print("shim ELF %s: base 0x%x, flat %d bytes, kernel +0x%x (%d), dtb +0x%x, ramdisk +0x%x (%d)"
          % (sha(elf)[:16], base, len(flat), val["kernel"] - base, val["kernel_size"], val["dtb"] - base,
             val["ramdisk"] - base, val["ramdisk_size"]))
    if not report(L == flat, "boot kernel part (%d bytes) == the shim ELF's flat image (%d bytes)"
                  % (len(L), len(flat))):
        return None
    ok = report(S["kernel_size"][2] == 0xfff1 and S["ramdisk_size"][2] == 0xfff1,
                "kernel_size/ramdisk_size are absolute linker symbols")
    ok &= report(named[".kernel"] == (val["kernel"], val["kernel_size"])
                 and named[".ramdisk"] == (val["ramdisk"], val["ramdisk_size"])
                 and named[".dtb"][0] == val["dtb"],
                 "symbols == their sections (.kernel, .dtb, .ramdisk)")
    reg = {".text": named[".text"], ".kernel": (val["kernel"], val["kernel_size"]),
           ".dtb": named[".dtb"], ".ramdisk": (val["ramdisk"], val["ramdisk_size"]), ".got": named[".got"]}
    rel = {k: (a - base, a - base + n) for k, (a, n) in reg.items()}
    ok &= report(all(0 <= lo < hi <= len(flat) for lo, hi in rel.values()),
                 "every shim region inside the flat image: %s" % {k: "%#x-%#x" % v for k, v in rel.items()})
    srt = sorted(rel.values())
    ok &= report(all(a[1] <= b[0] for a, b in zip(srt, srt[1:])), "shim regions do not overlap")
    if not ok:
        return None
    # R4 S15: the copy lengths the linked code really uses agree with the ELF size metadata
    g0, g1 = rel[".got"]
    words = struct.unpack_from("<%dQ" % ((g1 - g0) // 8), flat, g0)
    stray = [w for w in words if w and w not in info["values"]]
    ok &= report(not stray, "every GOT word is 0 or a linker symbol value (stray: %s)" % [hex(w) for w in stray[:4]])
    try:
        loads = got_loads(flat, base, named, S["arch_load_kernel"][:2])
    except (ShimError, struct.error) as x:
        loads = []
        ok &= report(False, "arch_load_kernel: %s" % x)
    lv = sorted({v for _, _, v in loads})
    ok &= report(lv == sorted({val["kernel_size"], val["ramdisk_size"]}),
                 "arch_load_kernel's GOT copy-length operands %s == kernel_size %d and ramdisk_size %d"
                 % (lv, val["kernel_size"], val["ramdisk_size"]))
    k0, k1 = rel[".kernel"]
    d0, d1 = rel[".dtb"]
    r0, r1 = rel[".ramdisk"]
    img, dtb, rd = flat[k0:k1], flat[d0:d1], flat[r0:r1]
    ok &= report(img[0x38:0x3c] == ARM64_MAGIC, "the shim's kernel region starts with an arm64 Image header")
    tot = struct.unpack_from(">I", dtb, 4)[0] if len(dtb) >= 40 else 0
    ok &= report(dtb[:4] == b"\xd0\x0d\xfe\xed" and tot == len(dtb),
                 "the shim's dtb region is one FDT of exactly its size (totalsize %d, region %d)" % (tot, len(dtb)))
    try:
        fdt_bytes(dtb)
    except DTBError as x:
        ok &= report(False, "the shim's DTB: %s" % x)
    # every other plausible copy must agree with the shim's view, i.e. there is none
    imgs = [p - 0x38 for p in find_all(r, ARM64_MAGIC, 0x38)]
    ok &= report(imgs == [page + k0], "the only arm64 Image header in recovery.img is the shim's at %d (%s)"
                 % (page + k0, imgs[:4]))
    fdts = []
    for p in find_all(flat, b"\xd0\x0d\xfe\xed"):
        if k0 <= p < k1 or p + 8 > len(flat):
            continue
        t = struct.unpack_from(">I", flat, p + 4)[0]
        if 40 <= t <= FDT_MAX and p + t <= len(flat):
            try:
                fdt_bytes(flat[p:p + t])
                fdts.append(p)
            except DTBError:
                pass
    ok &= report(fdts == [d0], "the only valid FDT in the loader outside the Image is the shim's at %d (%s)"
                 % (d0, fdts[:4]))
    if not ok:
        return None
    return {"image": img, "dtb": dtb, "ramdisk": rd, "flat": flat, "fdt_buf": S["fdt_buf"][1], "base": base,
            "elf_sha256": sha(elf), "flat_sha256": sha(flat), "page": page}


def parent_check(r, p):
    """R4 S20: pack-rom-ram.py keeps the parent's header except the kernel size (8..11) and the
    id (576..607), copies the ramdisk/second/dt parts, zero-pads every part and the image to the
    parent's size."""
    page = BOOT_PAGE
    ok = report(len(r) == len(p) and len(p) >= page and p[:8] == b"ANDROID!",
                "recovery.img size %d == parent size %d" % (len(r), len(p)))
    if not ok:
        return False
    diff = [i for i in range(page) if r[i] != p[i]]
    ok &= report(all(8 <= i < 12 or 576 <= i < 608 for i in diff),
                 "header: only the kernel size and the id differ from the parent (bytes %s)"
                 % [i for i in diff if not (8 <= i < 12 or 576 <= i < 608)][:8])
    al = lambda v: (v + page - 1) // page * page
    pr, pp, posr, posp = {}, {}, page, page
    for n, f in (("kernel", 8), ("ramdisk", 16), ("second", 24), ("dt", 40)):
        lr, lp = struct.unpack_from("<I", r, f)[0], struct.unpack_from("<I", p, f)[0]
        if posr + al(lr) > len(r) or posp + al(lp) > len(p):
            return report(False, "%s part outside the image" % n)
        pr[n], pp[n] = r[posr:posr + lr], p[posp:posp + lp]
        ok &= report(not any(r[posr + lr:posr + al(lr)]), "%s part padding is zero" % n)
        posr += al(lr)
        posp += al(lp)
    for n in ("ramdisk", "second", "dt"):
        ok &= report(pr[n] == pp[n], "boot %s part identical to the parent's (%d bytes)" % (n, len(pr[n])))
    return ok


def parse_shim_config(data):
    """The four shim config values; ValueError on anything unparsable (S25)."""
    cfg = {}
    for line in data.decode("ascii", "replace").splitlines():
        k, _, v = line.strip().partition("=")
        if k in SHIM_CONFIG:
            if k in cfg:
                raise ValueError("%s twice" % k)
            cfg[k] = int(v, 0)
    return cfg


def handoff_model(dtb, buf_size, entry, rd_size, shim_src, tmp):
    """R4 S16: the FDT the shim hands to the kernel. ramdisk_handler_patch_dtb() (drivers/
    ramdisk-handler.c) run on the shim's own libfdt sources: fdt_open_into(dtb, fdt_buf zeroed,
    sizeof fdt_buf), /chosen linux,initrd-start = RAMDISK_ENTRY, linux,initrd-end = RAMDISK_ENTRY +
    ramdisk_size (u64). Returns (rc, message, fdt bytes or None)."""
    lib = os.path.join(shim_src, "lib", "libfdt")
    srcs = [os.path.join(lib, f) for f in ("fdt.c", "fdt_ro.c", "fdt_rw.c", "fdt_strerror.c", "fdt_wip.c")]
    if not all(os.path.exists(f) for f in srcs):
        return 1, "shim libfdt sources missing under %s" % lib, None
    c = os.path.join(tmp, "handoff.c")
    open(c, "w").write(BR.HANDOFF_C)
    exe = os.path.join(tmp, "handoff")
    try:
        cp = subprocess.run(["gcc", "-O2", "-w", "-DS32_MAX=0x7fffffff", "-I" + os.path.join(shim_src, "include",
                             "lib", "libfdt"), "-o", exe, c] + srcs, capture_output=True, text=True, timeout=120)
        if cp.returncode:
            return 1, "model build failed: %s" % cp.stderr[-300:], None
        i, o = os.path.join(tmp, "in.dtb"), os.path.join(tmp, "out.fdt")
        open(i, "wb").write(dtb)
        cp = subprocess.run([exe, i, o, str(buf_size), str(entry), str(rd_size)], capture_output=True, text=True,
                            timeout=60)
    except (OSError, subprocess.SubprocessError) as x:
        return 1, "model: %s" % x, None
    return cp.returncode, cp.stdout.strip(), (open(o, "rb").read() if cp.returncode == 0 else None)


def check_shim_source(shim_src, cs):
    """The approved shim source: the pack's shim-src is a git worktree at a pinned shim commit with
    no tracked changes, and shim-out/.config (sha256 cs, read once by the caller) is that commit's
    pinned config. True only if all of that holds."""
    try:
        h = subprocess.run(["git", "-C", shim_src, "rev-parse", "HEAD"], capture_output=True, text=True, timeout=60)
        st = subprocess.run(["git", "-C", shim_src, "status", "--porcelain", "--untracked-files=no"],
                            capture_output=True, text=True, timeout=120)
    except (OSError, subprocess.SubprocessError) as x:
        return report(False, "shim source: %s" % x)
    c = h.stdout.strip() if h.returncode == 0 else None
    pin = PP.PINNED_SHIM_SOURCES.get(c)
    ok = report(pin is not None, "shim source commit %s is a pinned approved shim (%s)"
                % (c, ", ".join(x[:9] for x in PP.PINNED_SHIM_SOURCES)))
    ok &= report(st.returncode == 0 and not st.stdout.strip(), "shim source has no tracked changes")
    ok &= report(pin is not None and cs == pin["config_sha256"], "shim config %s is the pinned approved config"
                 % (cs or "missing")[:16])
    return ok


def check_ramdisk(sv, rec_rd):
    """R4 S16: the shim's ramdisk is a pinned one and the record's."""
    rd = sv["ramdisk"]
    pin = BR.PINNED_RAMDISKS.get(sha(rd))
    report(pin is not None and pin[0] == len(rd), "the shim's ramdisk (%d bytes, %s) is a pinned ramdisk %s"
           % (len(rd), sha(rd)[:16], pin and pin[1]))
    if rec_rd is not None:
        report(rec_rd == (sha(rd), len(rd)), "the shim's ramdisk == the record's ramdisk")


def check_handoff(sv, cfg_bytes, shim_src, tmp):
    """R4 S16: report the embedded DTB and the handoff FDT, verify the patch succeeds and changes
    only /chosen linux,initrd-start/-end. cfg_bytes: shim-out/.config, read once by the caller and
    already matched to its pin (S25)."""
    rd = sv["ramdisk"]
    try:
        cfg = parse_shim_config(cfg_bytes)
    except ValueError as x:
        return report(False, "shim config unparsable: %s" % x)
    if not report(set(cfg) == set(SHIM_CONFIG), "shim config has %s" % ", ".join(SHIM_CONFIG)):
        return False
    report(cfg["CONFIG_FDT_BUF_SIZE"] == sv["fdt_buf"], "fdt_buf (%d bytes in the ELF) == CONFIG_FDT_BUF_SIZE %d"
           % (sv["fdt_buf"], cfg["CONFIG_FDT_BUF_SIZE"]))
    report(cfg["CONFIG_TEXT_BASE"] == sv["base"], "shim linked at CONFIG_TEXT_BASE 0x%x" % cfg["CONFIG_TEXT_BASE"])
    e, n = cfg["CONFIG_RAMDISK_ENTRY"], len(rd)
    report(e + n <= cfg["CONFIG_TEXT_BASE"] and e + n <= cfg["CONFIG_PAYLOAD_ENTRY"],
           "initramfs 0x%x..0x%x below the loader (0x%x) and the kernel (0x%x)"
           % (e, e + n, cfg["CONFIG_TEXT_BASE"], cfg["CONFIG_PAYLOAD_ENTRY"]))
    rc, msg, fdt = handoff_model(sv["dtb"], sv["fdt_buf"], e, n, shim_src, tmp)
    if not report(rc == 0 and fdt is not None, "handoff model (shim libfdt): %s" % msg):
        return False
    print("embedded DTB  %s (%d bytes)" % (sha(sv["dtb"]), len(sv["dtb"])))
    print("handoff FDT   %s (%d-byte fdt_buf; initrd 0x%x..0x%x)" % (sha(fdt), len(fdt), e, e + n))
    try:
        hn, _h, hr = fdt_bytes(fdt)
        en, _e, er = fdt_bytes(sv["dtb"])
    except DTBError as x:
        return report(False, "handoff FDT: %s" % x)
    want = {"linux,initrd-start": struct.pack(">Q", e), "linux,initrd-end": struct.pack(">Q", e + n)}
    diff = sorted("%s:%s" % (nd, pr) for nd in set(hn) | set(en)
                  for pr in set(hn.get(nd, {})) | set(en.get(nd, {}))
                  if hn.get(nd, {}).get(pr) != en.get(nd, {}).get(pr)
                  and not (nd == "/chosen" and pr in want and hn[nd].get(pr) == want[pr]))
    report(set(hn) == set(en) and hr == er and not diff and all(hn.get("/chosen", {}).get(k) == v
                                                                for k, v in want.items()),
           "handoff FDT == embedded DTB + /chosen linux,initrd-start/-end only%s" % (" (differ %s)" % diff[:6] if diff else ""))
    return True


RECORD_NEED = ("tool", "tool_sha256", "head", "tracked_changes", "guard_commit", "survey_driver_blob",
               "tree", "build_dir_source", "image_sha256", "image_size", "ikconfig_sha256",
               "config_sha256", "trial_dtb_sha256", "ref_dtb_sha256", "ramdisk_sha256", "ramdisk_size")


def check_pack(record, recovery, shim, trial, ref, parent, shim_src, tmp):
    """S10, R3 P2, R4 S15/S16/S19/S20. Returns the DTB the shim loads from recovery.img or None."""
    try:
        rec = json.load(open(record))
    except (OSError, ValueError) as e:
        report(False, "record %s unreadable: %s" % (record, e))
        return None
    if not report(isinstance(rec, dict) and all(k in rec for k in RECORD_NEED), "record has every field"):
        return None
    terr = BR.record_type_errors(rec)
    if not report(not terr, "record field types (%s)" % (", ".join(terr[:6]) or "ok")):
        return None
    print("record %s  %s (HEAD %s)" % (sha(open(record, "rb").read()), record, rec["head"]))
    report(rec["tool"] == "mm0a-build-record" and rec["tool_sha256"] == sha(open(BR_PATH, "rb").read()),
           "record made by this tree's mm0a-build-record.py")
    g = rec["guard_commit"]
    report(g in BR.PINNED_GUARDS, "guard commit %s is a pinned approved guard (pinned: %s)"
           % (g, sorted(BR.PINNED_GUARDS) or "none yet"))
    report(rec["survey_driver_blob"] in BR.PINNED_SURVEY_BLOBS,
           "survey driver blob %s is a pinned reviewed one" % rec["survey_driver_blob"])
    report(rec["tracked_changes"] == [], "tree had no tracked changes when built")
    report(rec["build_dir_source"] == rec["tree"], "build dir source is the tree")
    report(rec["ikconfig_sha256"] is not None and rec["ikconfig_sha256"] == rec["config_sha256"],
           "Image's embedded config == build .config")
    report(sha(open(trial, "rb").read()) == rec["trial_dtb_sha256"], "--trial is the record's trial DTB")
    report(sha(open(ref, "rb").read()) == rec["ref_dtb_sha256"], "--ref is the record's reference DTB")

    try:
        r = open(recovery, "rb").read()
        elf = open(shim, "rb").read()
    except OSError as x:                    # a controlled FAIL, not a traceback (R4 S19)
        report(False, "pack input unreadable: %s" % x)
        return None
    print("recovery %s  %s" % (sha(r), recovery))
    sv = shim_view(r, elf)
    if sv is None:
        return None
    print("pack policy %s  %s (not part of the build record)" % (sha(open(PP_PATH, "rb").read()), PP_PATH))
    cfgp = os.path.join(os.path.dirname(os.path.abspath(shim)), ".config")
    try:                                    # S25: read and hash the shim config once
        cfg_bytes = open(cfgp, "rb").read()
    except OSError as x:
        cfg_bytes = None
        report(False, "shim config unreadable: %s" % x)
    cfg_sha = sha(cfg_bytes) if cfg_bytes is not None else None
    pin = PP.PINNED_SHIMS.get(sv["flat_sha256"])
    report(pin is not None and pin == {"elf": sv["elf_sha256"], "config": cfg_sha},
           "shim pinned: flat %s, uniLoader.o %s, .config %s (pinned shims: %d)"
           % (sv["flat_sha256"][:16], sv["elf_sha256"][:16], (cfg_sha or "missing")[:16], len(PP.PINNED_SHIMS)))
    try:
        p = open(parent, "rb").read()
    except OSError as x:
        report(False, "parent: %s" % x)
        p = None
    if p is not None:
        report(sha(p) in PP.PINNED_PARENTS, "parent %s is the pinned packer parent" % sha(p)[:16])
        parent_check(r, p)
    check_ramdisk(sv, (rec["ramdisk_sha256"], rec["ramdisk_size"]))
    if check_shim_source(shim_src, cfg_sha) and cfg_bytes is not None:
        check_handoff(sv, cfg_bytes, shim_src, tmp)
    else:                                   # S25: no handoff model on an unpinned config
        print("NOTE  handoff FDT not computed: the shim source or config pin failed")
    img, dtb = sv["image"], sv["dtb"]
    report(len(img) == rec["image_size"] and sha(img) == rec["image_sha256"],
           "the shim's Image (%d bytes) == record %s" % (len(img), rec["image_sha256"][:16]))
    ik = BR.ikconfig(img)
    report(ik is not None and sha(ik) == rec["ikconfig_sha256"], "extracted Image's embedded config == record")
    lines = (ik or b"").decode("ascii", "replace").splitlines()
    for line in BR.REQUIRED_CONFIG:
        report(line in lines, "extracted Image config: %s" % line)
    gm = BR.PINNED_GUARDS.get(g) if isinstance(g, str) else None
    gm = gm or BR.GUARD_MARKER
    report(gm.encode() in img, "extracted Image holds the guard marker %r" % gm)
    report(BR.SURVEY_MARKER.encode() in img, "extracted Image holds the survey marker %r" % BR.SURVEY_MARKER)
    report(sha(dtb) == rec["trial_dtb_sha256"], "the shim's DTB == record trial DTB %s" % rec["trial_dtb_sha256"][:16])
    print("binding: HEAD %s guard %s survey blob %s Image %s DTB %s shim %s"
          % (rec["head"], g, rec["survey_driver_blob"], sha(img), sha(dtb), sv["flat_sha256"]))
    return dtb


class _TimedSubprocess:
    """i14check.py's tree() runs dtc through `subprocess`; this gives it a timeout (R4 S19)."""
    CalledProcessError = subprocess.CalledProcessError

    def check_output(self, *a, **k):
        k.setdefault("timeout", DTC_TIMEOUT)
        return subprocess.check_output(*a, **k)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--trial", required=True)
    ap.add_argument("--ref", required=True)
    ap.add_argument("--i14check", required=True)
    ap.add_argument("--dtc", required=True)
    ap.add_argument("--config")
    ap.add_argument("--dts-dir")
    ap.add_argument("--record")
    ap.add_argument("--recovery")
    ap.add_argument("--shim-elf", help="the pack's shim-out/uniLoader.o (its .config next to it)")
    ap.add_argument("--shim-src", help="the pack's shim-src (default: ../shim-src from --shim-elf)")
    ap.add_argument("--parent", help="the packer's parent recovery image (pinned)")
    a = ap.parse_args()

    print("trial    %s  %s" % (sha(open(a.trial, "rb").read()), a.trial))
    print("ref      %s  %s" % (sha(open(a.ref, "rb").read()), a.ref))
    pack = bool(a.record and a.recovery and a.shim_elf and a.parent)
    tmp = tempfile.TemporaryDirectory()
    cmp_dtb = a.trial
    if pack:
        src = a.shim_src or os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(a.shim_elf))), "shim-src")
        dtb = check_pack(a.record, a.recovery, a.shim_elf, a.trial, a.ref, a.parent, src, tmp.name)
        if dtb is not None:
            cmp_dtb = os.path.join(tmp.name, "extracted.dtb")
            open(cmp_dtb, "wb").write(dtb)
    elif a.record or a.recovery or a.shim_elf or a.parent:
        report(False, "--record, --recovery, --shim-elf and --parent go together")

    try:
        tn, tph, rsv_t = fdt_bytes(open(cmp_dtb, "rb").read())
        rn, _rph, rsv_r = fdt_bytes(open(a.ref, "rb").read())
    except DTBError as e:
        report(False, "malformed DTB: %s" % e)
        print("mm0a-dt-check: FAIL (%d)" % bad)
        return 1
    traw = open(cmp_dtb, "rb").read()
    added, removed = sorted(set(tn) - set(rn)), sorted(set(rn) - set(tn))
    report(added == ["/pd-survey"] and not removed,
           "raw node set: reference + exactly /pd-survey (added %s, removed %s)" % (added[:8], removed[:8]))
    vdiff = sorted("%s:%s" % (nd, pr) for nd in set(tn) & set(rn) for pr in set(tn[nd]) | set(rn[nd])
                   if (nd, pr) != ("/", "model") and tn[nd].get(pr) != rn[nd].get(pr))
    report(not vdiff, "every common-node property byte-identical except /model%s"
           % ("" if not vdiff else ": differ %s" % vdiff[:8]))
    report(rsv_t == rsv_r, "memory reservation block identical")

    ns = {}
    exec(compile(open(a.i14check).read().split("\nP = ")[0], a.i14check, "exec"), ns)
    ns["B"], ns["DTC"], ns["subprocess"] = "", a.dtc, _TimedSubprocess()
    try:
        t, r = ns["tree"](cmp_dtb[:-4]), ns["tree"](a.ref[:-4])
    except (subprocess.SubprocessError, OSError) as e:
        report(False, "dtc (tree compare) failed: %s" % str(e)[:200])
        print("mm0a-dt-check: FAIL (%d)" % bad)
        return 1
    d = {k: (r.get(k), t.get(k)) for k in set(t) | set(r) if t.get(k) != r.get(k)}
    print("tree diff (ref -> trial), %d properties:" % len(d))
    for k in sorted(d):
        print("   %s: %s -> %s" % (k, d[k][0], d[k][1]))
    report(d == {k: (None, v) for k, v in SURVEY_TREE.items()},
           "item 3: only property difference is /pd-survey with exactly its six properties")

    tm = strs(tn["/"].get("model"))
    print("trial /model: %s" % tm)
    print("ref   /model: %s" % strs(rn["/"].get("model")))
    report(tm == [MODEL], "item 4: trial /model is the brief's string")
    sv = tn.get("/pd-survey", {})
    report(sorted(sv) == SURVEY_PROPS, "raw /pd-survey property set: %s" % sorted(sv))
    ph = sv.get("samsung,pmu-syscon", b"")
    tgt = tph.get(struct.unpack(">I", ph)[0]) if len(ph) == 4 else None
    report(tgt == PMU_PATH, "item 5: samsung,pmu-syscon resolves to %s" % tgt)
    pn = tn.get(tgt or "", {})
    report(strs(pn.get("compatible")) == ["samsung,exynos9810-pmu", "samsung,exynos7-pmu", "syscon"],
           "item 5: target compatible = %s" % strs(pn.get("compatible")))
    parent = tn.get((tgt or "/").rsplit("/", 1)[0] or "/", {})
    ac = struct.unpack(">I", parent["#address-cells"])[0] if len(parent.get("#address-cells", b"")) == 4 else 2
    sc = struct.unpack(">I", parent["#size-cells"])[0] if len(parent.get("#size-cells", b"")) == 4 else 1
    reg = pn.get("reg", b"")
    cells = struct.unpack(">%dI" % (len(reg) // 4), reg[:len(reg) // 4 * 4])
    base = size = None
    if len(cells) == ac + sc and len(reg) % 4 == 0:
        base = sum(c << (32 * (ac - 1 - i)) for i, c in enumerate(cells[:ac]))
        size = sum(c << (32 * (sc - 1 - i)) for i, c in enumerate(cells[ac:]))
    report(base == 0x14060000 and size == 0x10000, "item 5: target reg -> %s+%s" % (base, size))
    for prop in ("clocks", "resets", "hwlocks", "power-domains"):
        report(bool(pn) and prop not in pn, "item 5: target has no %s" % prop)
    report(strs(pn.get("status")) in (None, ["okay"]), "item 5: target status %s" % strs(pn.get("status")))
    ufs = [x for x in tn if x.endswith("ufs@11120000")]
    report(len(ufs) == 1 and "crownlte,read-only-diagnostic" in tn[ufs[0]],
           "item 6: UFS node %s has crownlte,read-only-diagnostic" % ufs)
    for s in (b"ref_clk", b"ref-clk-freq"):
        report(s not in traw, "item 6: no %r string in the DTB" % s.decode())
    if a.config:
        cfg = open(a.config).read().splitlines()
        for line in BR.REQUIRED_CONFIG:
            report(line in cfg, "item 6 config: %s" % line)
    if a.dts_dir:
        users = sorted(os.path.basename(f) for f in glob.glob(os.path.join(a.dts_dir, "*.dts*"))
                       if "exynos9810-crownlte-mm0a-survey.dtsi" in open(f, errors="replace").read())
        report(users == ["exynos9810-crownlte-romram-v23a-int16-mm0a.dts"],
               "only the mm0a trial DTS includes the survey dtsi: %s" % users)

    if bad:
        print("mm0a-dt-check: FAIL (%d)" % bad)
        return 1
    if not pack:
        print("NOT RUN: pack checks (--record, --recovery, --shim-elf, --parent)")
        print("mm0a-dt-check: PARTIAL (build-stage checks passed; pack checks not run)")
        return 3
    print("mm0a-dt-check: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
