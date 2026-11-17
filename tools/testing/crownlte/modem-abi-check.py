#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
crownlte modem_v1 user-ABI and safety check (Documentation/crownlte/modem-1.md).
Compares the 6.12 port with the 4.9 sources it replaces:

  A1 every IOCTL_* number of 4.9 modem_prj.h is defined identically;
  A2 enum modem_state order is identical;
  A3 struct sizes/offsets of the ioctl payloads (modem_firmware,
     modem_sec_req, crash_reason, std_dload_info, shmem_srinfo) equal the
     4.9 definitions compiled the same way;
  A4 the mif_pdata node of the trial DTB equals the 4.9 DTB node, property
     by property, except the documented 6.12 changes;
  A5 node and sysfs names: iodev names created, sysfs attribute names,
     the modem_ctrl_ss310ap.ds_detect module parameter in the built object;
  S1 the driver has no file, block-device or VFS call (it can never write
     EFS or RADIO), no panic() (D5), no payload printer;
  P1 no log call prints bytes from the CP or from userspace (only scalars
     and kernel-owned strings; see the P1 block).

usage: modem-abi-check.py --k49 /root/crownlte-hid-kernel --tree /mnt/ssd/modem1
       --dtb <romram-v23a-modem-m0.dtb> --dtc <dtc> [--obj <out>/drivers/misc/modem_v1]
Exit 0 = PASS. With --tree pointing at a mutated copy, it must FAIL.
"""
import argparse, os, re, subprocess, sys, tempfile

ap = argparse.ArgumentParser()
ap.add_argument("--k49", required=True)
ap.add_argument("--tree", required=True)
ap.add_argument("--dtb", required=True)
ap.add_argument("--dtc", required=True)
ap.add_argument("--obj")
a = ap.parse_args()

fails = []
checks = 0

def check(cond, msg):
    global checks
    checks += 1
    if not cond:
        fails.append(msg)

def read(p):
    return open(p, encoding="utf-8", errors="replace").read()

K = os.path.join(a.k49, "drivers/misc/modem_v1")
P = os.path.join(a.tree, "drivers/misc/modem_v1")
k_prj = read(os.path.join(K, "modem_prj.h"))
p_abi = read(os.path.join(P, "include/modem_ioctl.h"))

# A1 ioctl numbers
io_re = re.compile(r"#define\s+(IOCTL_\w+)\s+_IO\('(.)',\s*(0x[0-9a-fA-F]+)\)")
k_io = {n: (t, int(v, 16)) for n, t, v in io_re.findall(k_prj)}
p_io = {n: (t, int(v, 16)) for n, t, v in io_re.findall(p_abi)}
check(len(k_io) >= 35, "too few 4.9 ioctls parsed: %d" % len(k_io))
for n, v in k_io.items():
    check(p_io.get(n) == v, "ioctl %s: 4.9 %s, 6.12 %s" % (n, v, p_io.get(n)))
for n in p_io:
    check(n in k_io, "ioctl %s not in 4.9" % n)

# A2 enum modem_state
def enum_names(src, name):
    m = re.search(r"enum %s \{(.*?)\};" % name, src, re.S)
    if not m:
        return None
    body = re.sub(r"/\*.*?\*/", "", m.group(1), flags=re.S)
    return [x.split("=")[0].strip() for x in body.split(",") if x.strip()]

k_ms = enum_names(k_prj, "modem_state")
p_ms = enum_names(p_abi, "modem_state")
check(k_ms is not None and k_ms == p_ms, "enum modem_state: 4.9 %s 6.12 %s" % (k_ms, p_ms))
check(enum_names(k_prj, "cp_boot_mode") == enum_names(p_abi, "cp_boot_mode"), "enum cp_boot_mode")

# A3 struct layouts: compile both definitions with the host compiler
def struct_src(src, name):
    m = re.search(r"(struct %s \{.*?\}[^;]*;)" % name, src, re.S)
    return m.group(1) if m else None

k_lm = read(os.path.join(K, "link_device_memory.h"))
k_sipc = read(os.path.join(K, "include/sipc5.h"))
k_shm = read(os.path.join(K, "link_device_shmem.c"))
k_structs = {
    "modem_firmware": struct_src(k_prj, "modem_firmware"),
    "modem_sec_req": struct_src(k_prj, "modem_sec_req"),
    "crash_reason": struct_src(k_lm, "crash_reason"),
    "std_dload_info": struct_src(k_sipc, "std_dload_info"),
    "shmem_srinfo": struct_src(k_shm, "shmem_srinfo"),
}
fields = {
    "modem_firmware": ["binary", "size", "m_offset", "b_offset", "mode", "len"],
    "modem_sec_req": ["mode", "size_boot", "size_main", "dummy"],
    "crash_reason": ["owner", "string"],
    "std_dload_info": ["size", "mtu", "num_frames"],
    "shmem_srinfo": ["size", "buf"],
}

def layout(prog_src, extra_flags):
    with tempfile.TemporaryDirectory() as d:
        c = os.path.join(d, "l.c")
        open(c, "w").write(prog_src)
        exe = os.path.join(d, "l")
        r = subprocess.run(["cc", "-O0", "-o", exe, c] + extra_flags,
                           capture_output=True, text=True)
        if r.returncode:
            return "BUILD: " + r.stderr[:400]
        return subprocess.run([exe], capture_output=True, text=True).stdout

def printer(names):
    out = ""
    for s in names:
        out += '\tprintf("%s size %%zu\\n", sizeof(struct %s));\n' % (s, s)
        for f in fields[s]:
            out += '\tprintf("%s.%s off %%zu\\n", offsetof(struct %s, %s));\n' % (s, f, s, f)
    return out

hdr = ("#include <stdio.h>\n#include <stddef.h>\n#include <stdint.h>\n"
       "typedef uint32_t u32; typedef uint8_t u8;\n#define __packed __attribute__((packed))\n"
       "#define CRASH_REASON_SIZE 512\n")
missing = [s for s, v in k_structs.items() if not v]
check(not missing, "4.9 struct not found: %s" % missing)
k_prog = hdr + "\n".join(v for v in k_structs.values() if v) + \
    "\nint main(void) {\n" + printer(k_structs) + "\treturn 0;\n}\n"
p_prog = ("#include <stdio.h>\n#include <stddef.h>\n#include \"modem_ioctl.h\"\n"
          "int main(void) {\n" + printer(k_structs) + "\treturn 0;\n}\n")
k_lay = layout(k_prog, [])
p_lay = layout(p_prog, ["-I", os.path.join(P, "include")])
check(not k_lay.startswith("BUILD") and k_lay == p_lay,
      "struct layouts differ:\n4.9:\n%s\n6.12:\n%s" % (k_lay, p_lay))

# A4 the mif_pdata node: 4.9 DTB (decompiled source) against the trial DTB
dts49 = read(os.path.join(a.k49, "arch/arm64/boot/dts/exynos/exynos9810-crownlte_eur_open_26.dts"))

def node_block(text, start_re):
    m = re.search(start_re, text, re.M)
    if not m:
        return None
    i = text.index("{", m.start())
    depth = 0
    for j in range(i, len(text)):
        if text[j] == "{":
            depth += 1
        elif text[j] == "}":
            depth -= 1
            if depth == 0:
                return text[m.start():j + 2]
    return None

def normalise(node_text):
    """dtc round trip: identical properties print identically"""
    with tempfile.TemporaryDirectory() as d:
        src = os.path.join(d, "n.dts")
        open(src, "w").write("/dts-v1/;\n/ {\n#address-cells = <2>;\n#size-cells = <1>;\n"
                             + node_text + "\n};\n")
        r = subprocess.run([a.dtc, "-q", "-I", "dts", "-O", "dts", src],
                           capture_output=True, text=True)
        return r.stdout if r.returncode == 0 else None

def props(dts_text):
    """{path: value} for every property under mif_pdata"""
    out, path = {}, []
    for line in dts_text.splitlines():
        s = line.strip()
        if s.endswith("{"):
            n = s[:-1].strip()
            if n != "/":
                path.append(n)
        elif s.startswith("};"):
            if path:
                path.pop()
            elif s == "};":
                pass
        elif s.endswith(";") and path and path[0] == "mif_pdata":
            k = s[:-1].split("=", 1)
            out["/".join(path[1:] + [k[0].strip()])] = k[1].strip() if len(k) > 1 else ""
    return out

n49 = node_block(dts49, r"^\tmif_pdata \{")
r = subprocess.run([a.dtc, "-q", "-I", "dtb", "-O", "dts", a.dtb], capture_output=True, text=True)
n612 = node_block(r.stdout, r"^\tmif_pdata \{")
check(n49 is not None and n612 is not None, "mif_pdata node not found")
if n49 and n612:
    p49 = props(normalise(n49) or "")
    p612 = props(normalise(n612) or "")
    check(len(p49) > 250, "4.9 node parse: %d properties" % len(p49))
    dropped = {"gpios", "pinctrl-names", "status", "linux,phandle", "phandle"}
    changed = {"interrupts"}
    added = {"samsung,pmu-syscon", "samsung,mif-devfreq", "samsung,int-devfreq",
             "samsung,crownlte-cp-readonly", "samsung,crownlte-g-cp"}
    for k, v in p49.items():
        if k in dropped or k in changed:
            continue
        check(p612.get(k) == v, "DT %s: 4.9 %s 6.12 %s" % (k, v, p612.get(k)))
    for k in p612:
        check(k in p49 or k in added, "DT property %s added without documentation" % k)
    for k in dropped:
        check(k not in p612 or k in ("status",), "DT %s should be dropped" % k)
    check(p612.get("interrupts") == "<0x00 0x4a 0x04 0x00 0x1b8 0x04>",
          "interrupts %s" % p612.get("interrupts"))
    check(p612.get("reg") == p49.get("reg") == "<0x00 0x10000 0x00>",
          "reg (10000.mif_pdata) %s / %s" % (p612.get("reg"), p49.get("reg")))
    check(p612.get("compatible") == p49.get("compatible"), "compatible")
    # iodevs that the driver creates (CONFIG_OPTION_REGION is "" as in 4.9)
    names = {k.split("/")[1]: v.strip('"') for k, v in p612.items()
             if k.startswith("iodevs/") and k.endswith("iod,name")}
    regions = {k.split("/")[1] for k in p612 if k.endswith("iod,option_region")}
    created = sorted(v for n, v in names.items() if n not in regions)
    want = sorted(["umts_cass", "umts_ipc0", "umts_ipc1", "umts_rfs0", "umts_csd",
                   "umts_router", "umts_dm0", "multipdp_hiprio", "multipdp",
                   "umts_boot0", "umts_ramdump0"] + ["rmnet%d" % i for i in range(8)])
    check(created == want, "created nodes %s" % created)

# A5 sysfs and module-parameter names
def attrs(src):
    return set(re.findall(r"DEVICE_ATTR_(?:RW|RO|WO)\((\w+)\)", src)) | \
        set(re.findall(r"__ATTR\((\w+),", src))
k_src = "".join(read(os.path.join(K, f)) for f in os.listdir(K) if f.endswith(".c")
                and f not in ("modem_klat.c", "modem_argos_notifier.c", "modem_pktlog.c",
                              "link_ctrlmsg_iosm.c", "link_device_memory_main.c",
                              "link_device_memory_command.c"))
p_src = "".join(read(os.path.join(P, f)) for f in os.listdir(P) if f.endswith(".c"))
check(attrs(k_src) == attrs(p_src), "sysfs attributes 4.9 %s 6.12 %s" %
      (sorted(attrs(k_src) - attrs(p_src)), sorted(attrs(p_src) - attrs(k_src))))
check('.name = "mif_sipc5"' in p_src, "platform driver name mif_sipc5")
check(re.search(r'module_param\(ds_detect, int, 06[46]4\)', read(os.path.join(P, "modem_ctrl_ss310ap.c")))
      is not None, "ds_detect module_param")
mk = "\n".join(l for l in read(os.path.join(P, "Makefile")).splitlines() if not l.lstrip().startswith("#"))
check(re.search(r"\bmodem_ctrl_ss310ap\.o\b", mk) is not None and "modem_v1-y" not in mk,
      "modem_ctrl_ss310ap.o must stay its own built-in object (param prefix)")
if a.obj:
    o = os.path.join(a.obj, "modem_ctrl_ss310ap.o")
    s = subprocess.run(["strings", o], capture_output=True, text=True).stdout
    check("modem_ctrl_ss310ap.ds_detect" in s, "built object lacks modem_ctrl_ss310ap.ds_detect")

# S1 safety: no file/block I/O, no panic, no payload printers
allc = {}
for d in (P, os.path.join(a.tree, "drivers/misc/mcu_ipc")):
    for f in os.listdir(d):
        if f.endswith((".c", ".h")):
            t = re.sub(r"/\*.*?\*/", "", read(os.path.join(d, f)), flags=re.S)
            # string and char literals carry words like "no panic" in log text
            t = re.sub(r'"(?:\\.|[^"\\])*"', '""', t)
            allc[os.path.join(d, f)] = re.sub(r"'(?:\\.|[^'\\])*'", "''", t)
bad = r"\b(filp_open|file_open_name|kernel_write|kernel_read|vfs_\w+|blkdev_\w+|bdev_\w+|" \
      r"submit_bio|bio_alloc|sys_open|ksys_\w+|kernel_read_file\w*|request_firmware\w*|" \
      r"panic|print_hex_dump\w*|pr_buffer|mif_pkt|pr_skb|mif_print_data)\s*\("
for f, t in allc.items():
    for m in re.finditer(bad, t):
        check(False, "%s: forbidden call %s" % (f, m.group(1)))
check(len(allc) > 15, "safety scan saw %d files" % len(allc))

# P1 privacy (fix round 1, S1): no log line carries bytes that come from the
# CP (shared memory, frame headers, CP text) or from userspace (ioctl
# buffers). Every printk-family call of modem_v1 and mcu_ipc is parsed:
#  - its conversions are scalars (%d %u %x ..., %p/%pS/%pK/%pa), or %s;
#  - a %s argument is one of the kernel-owned strings listed in ALLOW_S;
#  - no argument indexes or dereferences a byte buffer, reads CP memory a
#    byte at a time or copies from userspace (DENY);
#  - no argument is a name userspace chooses (UNAME, R2 S1): the task name
#    (current->comm: PR_SET_NAME can store an IMEI there; the logs carry the
#    TGID instead), file/dentry names, renameable net device names;
#  - the conversion count matches the argument count.
# The forced-crash reason (printed with %s) must be a literal at every call.
LOGF = re.compile(r"\b(mif_err|mif_info|mif_debug|mif_err_limited|mif_com_log|printk|"
                  r"pr_(?:err|info|warn|notice|debug|cont|emerg|alert|crit)(?:_ratelimited|_once)?|"
                  r"dev_(?:err|info|warn|notice|dbg|emerg|alert|crit)(?:_ratelimited|_once)?|"
                  r"netdev_(?:err|info|warn|dbg)|seq_printf|trace_printk)\s*\(")
SPEC = re.compile(r"%([-+ #0]*)(\*|\d+)?(?:\.(\*|\d+))?(hh|h|ll|l|z|t|j|L)?([a-zA-Z%])")
SCALAR = {"d", "i", "u", "x", "X", "o", "p", "pS", "pF", "pK", "pB", "pa"}
ALLOW_S = [re.compile(x) for x in (
    r"__func__", r"CONFIG_OPTION_REGION", r"tag", r"prop", r"names\[i\]",
    r"(?:\w+(?:\[\w+\])?(?:->|\.))*(?:name|link_name)",
    r"(?:mc_state|cp_state_str|mg_verdict_str|arrow|netdev_name|udl_str|dev_str)\((?:[^()]|\([^()]*\))*\)",
    r"[^?\"]+\?\s*\"[^\"]*\"\s*:\s*\"[^\"]*\"",
    r"iod->app \? iod->app : \"corresponding\"",
    r"\(err >= 0 && err < ARRAY_SIZE\(smc_err_string\) && smc_err_string\[err\]\) \? "
    r"smc_err_string\[err\] : \"NULL\"",
    r"crash_reason_string",
)]
# userspace-named objects (R2 S1): a task name (PR_SET_NAME can hold an IMEI),
# a file or dentry name, a renameable net device name
UNAME = re.compile(r"\bcomm\b|get_task_comm|\bd_name\b|\bf_path\b|\bd_iname\b|"
                   r"\b(?:ndev|netdev|net_dev|skb->dev)->name\b|\bnetdev_name\(\s*(?:ndev|iod->ndev|skb->dev)\b")
DENY = re.compile(r"\b(?:hdr|str|buf|buff|data|payload|text|msg|raw|bytes|frame|cmdline|bootlog|"
                  r"clk_tb|info|base|src|ptr)\s*(?:\[|->)|skb->data|->buff\b|"
                  r"\b(?:readb|ioread8|__raw_readb|memcpy_fromio|copy_from_user|strncpy_from_user|"
                  r"get_user)\s*\(|(?<!sizeof)\(\s*(?:const\s+)?(?:u8|s8|char|unsigned char)\s*\*\s*\)")


def p1_text(t):
    """comments and preprocessor lines removed, string literals kept"""
    t = re.sub(r"^[ \t]*#(?:[^\n]*\\\n)*[^\n]*", "", t, flags=re.M)
    out, i, n = [], 0, len(t)
    while i < n:
        c = t[i]
        if c in "\"'":
            j = i + 1
            while j < n and t[j] != c:
                j += 2 if t[j] == "\\" else 1
            out.append(t[i:j + 1]); i = j + 1
        elif t.startswith("/*", i):
            j = t.find("*/", i + 2); out.append(" "); i = (j + 2) if j >= 0 else n
        elif t.startswith("//", i):
            j = t.find("\n", i); out.append(" "); i = j if j >= 0 else n
        else:
            out.append(c); i += 1
    return "".join(out)


def p1_args(t, start):
    depth, i, n, cur, args = 0, start, len(t), [], []
    while i < n:
        c = t[i]
        if c in "\"'":
            j = i + 1
            while j < n and t[j] != c:
                j += 2 if t[j] == "\\" else 1
            cur.append(t[i:j + 1]); i = j + 1; continue
        if c in "([{":
            depth += 1
            if depth == 1:
                i += 1; continue
        elif c in ")]}":
            depth -= 1
            if depth == 0:
                args.append(" ".join("".join(cur).split()))
                return args
        elif c == "," and depth == 1:
            args.append(" ".join("".join(cur).split())); cur = []; i += 1; continue
        cur.append(c); i += 1
    return args


def p1_literal(a):
    lits = re.findall(r'"((?:\\.|[^"\\])*)"', a)
    return "".join(lits) if lits else None


def p1_convs(fmt):
    out, i = [], 0
    while True:
        m = SPEC.search(fmt, i)
        if not m:
            return out
        i = m.end()
        flags, width, prec, length, conv = m.groups()
        if conv == "%":
            continue
        if conv == "p":
            ext = re.match(r"[a-zA-Z0-9]*", fmt[i:]).group(0)
            i += len(ext)
            conv = "p" + ext
        for _ in range((width == "*") + (prec == "*")):
            out.append("*")
        out.append(conv)


p1_calls = 0
for d in (P, os.path.join(a.tree, "drivers/misc/mcu_ipc")):
    for f in sorted(os.listdir(d)):
        if not f.endswith((".c", ".h")):
            continue
        t = p1_text(read(os.path.join(d, f)))
        for m in LOGF.finditer(t):
            p1_calls += 1
            where = "%s:%d" % (f, t.count("\n", 0, m.start()) + 1)
            args = p1_args(t, m.end() - 1)
            fi = next((k for k, x in enumerate(args) if p1_literal(x) is not None), None)
            check(fi is not None, "%s: %s without a literal format" % (where, m.group(1)))
            if fi is None:
                continue
            vals = args[fi + 1:]
            convs = p1_convs(p1_literal(args[fi]))
            check(len(convs) == len(vals), "%s: %d conversions, %d arguments" %
                  (where, len(convs), len(vals)))
            for conv, val in zip(convs, vals):
                check(conv == "*" or conv == "s" or conv in SCALAR,
                      "%s: conversion %%%s prints buffer bytes" % (where, conv))
                check(not DENY.search(val), "%s: argument %r reads a CP/user buffer" % (where, val))
                check(not UNAME.search(val), "%s: argument %r is a userspace-chosen name" % (where, val))
                if conv == "s":
                    check(any(r.fullmatch(val) for r in ALLOW_S),
                          "%s: %%s argument %r is not a kernel-owned string" % (where, val))
check(p1_calls > 300, "P1 saw only %d log calls" % p1_calls)
shm = p1_text(read(os.path.join(P, "link_device_shmem.c")))
for m in re.finditer(r"\bshmem_forced_cp_crash\s*\(", shm):
    args = p1_args(shm, m.end() - 1)
    if args and args[0].startswith("struct mem_link_device"):
        continue	# the definition
    check(len(args) == 3 and re.fullmatch(r'"[^"]*"(?: "[^"]*")*', args[2]) is not None,
          "shmem_forced_cp_crash reason is not a literal: %r" % (args[2:],))


if fails:
    for f in fails[:40]:
        print("FAIL", f)
    print("modem-abi-check: FAIL %d of %d checks" % (len(fails), checks))
    sys.exit(1)
print("modem-abi-check: PASS %d checks (%d ioctls, %d DT properties, %d log calls)" %
      (checks, len(k_io), len(p49) if n49 and n612 else 0, p1_calls))
