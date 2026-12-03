#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
crownlte DT bus check (Documentation/crownlte/int13-fix.md).

For each flattened DTB given:
 1. I2C: two enabled children of one I2C bus at the same address (the
    children of an "i2c-bus" container when the bus node has one, as
    i2c-core-of.c registers them).
 2. I2C dummies: every driver in the source tree that creates an extra
    client at a fixed address (devm_i2c_new_dummy_device(),
    i2c_new_dummy_device(), i2c_new_ancillary_device(); the address a
    number, a #define or a constant expression of them, e.g. MAX77693's
    (0x4A >> 1); calls with a run-time address are listed as not checked)
    is matched to its DT
    nodes through its of_device_id compatibles; the extra client collides
    when the same bus has an enabled DT child at that address (int13 B1:
    the battery monitor's 0x66 dummy vs hw-1's PMIC node: -EBUSY at every
    boot) or another driver's dummy there. A call preceded by the comment
    "i2c-client-check: only-without <compatible>" is skipped when the DTB
    has an available node with that compatible (the code takes the other
    branch then).
 3. Pin groups: every "samsung,pins" entry "<bank>-<n>" must name a
    "<bank>-gpio-bank" child of the same pin controller (int13 B2: the NFC
    bus pins gpp5-0/1 under pinctrl@10430000, whose banks do not include
    gpp5: the HSI2C device was refused before its probe, silently).
Exit 1 on any finding.
Usage: dt-bus-check.py --src <kernel tree> --dtc <dtc> <dtb>...
"""
import argparse
import os
import re
import subprocess
import sys


class Node:
    def __init__(self, name, parent):
        self.name, self.parent, self.props, self.children = name, parent, {}, []

    def path(self):
        if self.parent is None:
            return "/"
        pp = self.parent.path()
        return (pp if pp != "/" else "") + "/" + self.name

    def compat(self):
        return re.findall(r'"([^"]*)"', self.props.get("compatible", ""))

    def enabled(self):
        st = self.props.get("status")
        return st is None or st.strip('"') in ("okay", "ok")


def load(dtc, dtb):
    txt = subprocess.check_output([dtc, "-q", "-I", "dtb", "-O", "dts", dtb], text=True)
    root, cur = None, None
    for line in txt.splitlines():
        t = line.strip()
        if not t or t.startswith("/dts-v1/") or t.startswith("//"):
            continue
        if t.endswith("{"):
            name = t[:-1].strip().split(":")[-1].strip()
            n = Node("" if name == "/" else name, cur)
            if cur is None:
                root = n
            else:
                cur.children.append(n)
            cur = n
        elif t.startswith("};"):
            cur = cur.parent
        else:
            k = t.rstrip(";")
            prop, val = (k.split(" = ", 1) + [""])[:2]
            cur.props[prop] = val
    return root


def walk(n):
    yield n
    for c in n.children:
        yield from walk(c)


def enabled_chain(n):
    while n is not None:
        if not n.enabled():
            return False
        n = n.parent
    return True


def cells(v):
    return [int(x, 16) if x.startswith("0x") else int(x) for x in re.findall(r"0x[0-9a-fA-F]+|\d+", v)]


def is_i2c_bus(n):
    return any("i2c" in c and "mux" not in c for c in n.compat()) or n.name.startswith("i2c@")


def resolve(tok, defs, depth=0):
    """int13-fix r1 (Sol R1-S4): a constant expression of numbers, #defines
    and the operators + - * << >> | & ( ), or None"""
    if depth > 8:
        return None
    tok = tok.strip()

    def sub(m):
        name = m.group(0)
        if name in defs:
            v = resolve(defs[name], defs, depth + 1)
            return "(%d)" % v if v is not None else name
        return name

    expr = re.sub(r"\b[A-Za-z_]\w*\b", sub, tok)
    expr = re.sub(r"(0x[0-9a-fA-F]+|\d+)[uUlL]+\b", r"\1", expr)
    if not re.fullmatch(r"[\s0-9a-fA-FxX()+\-*<>|&]*", expr) or not expr.strip():
        return None
    try:
        v = eval(expr, {"__builtins__": {}}, {})
    except Exception:
        return None
    return v if isinstance(v, int) and 0 <= v < 0x400 else None


def file_defines(path, text=None):
    if text is None:
        try:
            text = open(path, errors="replace").read()
        except OSError:
            return {}
    defs = {}
    for name, val in re.findall(r"^\s*#\s*define\s+(\w+)[ \t]+([^\n]+)", text, re.M):
        defs[name] = re.sub(r"/\*.*?\*/|//.*", "", val).strip()
    return defs


def scan_dummies(src, unresolved):
    """(compatibles, address, only_without, file:line) per fixed-address extra
    client; calls whose address is not a constant go to @unresolved"""
    out = []
    call = re.compile(r"(devm_i2c_new_dummy_device|i2c_new_dummy_device|i2c_new_ancillary_device)\s*\(([^;]*)\)\s*;")
    for top in ("drivers", "sound"):
        for dirpath, _, files in os.walk(os.path.join(src, top)):
            for f in files:
                if not f.endswith(".c"):
                    continue
                p = os.path.join(dirpath, f)
                try:
                    text = open(p, errors="replace").read()
                except OSError:
                    continue
                if "i2c_new_dummy_device" not in text and "i2c_new_ancillary_device" not in text:
                    continue
                if p.endswith("drivers/i2c/i2c-core-base.c"):
                    continue
                # this file's #defines and those of the headers it includes
                # (same directory or include/, one level)
                defs = {}
                for inc in re.findall(r'^\s*#\s*include\s+[<"]([^>"]+)[>"]', text, re.M):
                    for cand in (os.path.join(dirpath, inc), os.path.join(src, "include", inc)):
                        if os.path.isfile(cand):
                            defs.update(file_defines(cand))
                            break
                defs.update(file_defines(p, text))
                comps = re.findall(r'\.compatible\s*=\s*"([^"]+)"', text)
                lines = text.splitlines()
                for m in call.finditer(text):
                    args = [a.strip() for a in m.group(2).split(",")]
                    ln = text.count("\n", 0, m.start())
                    addr = resolve(args[-1], defs)
                    if addr is None:
                        unresolved.append("%s:%d %s(... %s)" % (os.path.relpath(p, src), ln + 1,
                                                               m.group(1), args[-1]))
                        continue
                    prev = " ".join(lines[max(0, ln - 2):ln + 1])
                    ow = re.search(r"i2c-client-check:\s*only-without\s+(\S+)", prev)
                    out.append((comps, addr, ow.group(1).rstrip("*/").strip() if ow else None,
                                "%s:%d" % (os.path.relpath(p, src), ln + 1)))
    return out


def bus_children(bus):
    """int13-fix r1 (Sol R1-S3): i2c-core-of.c registers the children of an
    "i2c-bus" container when the adapter node has one, else its own"""
    for c in bus.children:
        if c.name == "i2c-bus":
            return c.children
    return bus.children


def check(dtb, root, dummies):
    bad = []
    nodes = list(walk(root))
    avail_compat = set()
    for n in nodes:
        if enabled_chain(n):
            avail_compat.update(n.compat())
    # 1 + 2
    for bus in nodes:
        if not is_i2c_bus(bus) or not enabled_chain(bus):
            continue
        users = {}
        kids = bus_children(bus)
        for c in kids:
            if "reg" in c.props and c.enabled():
                a = cells(c.props["reg"])[0]
                users.setdefault(a, []).append("DT " + c.name)
        for c in kids:
            if not c.enabled():
                continue
            for comps, addr, only_without, where in dummies:
                if not set(comps) & set(c.compat()):
                    continue
                if only_without and only_without in avail_compat:
                    continue
                users.setdefault(addr, []).append("dummy of %s (%s)" % (c.name, where))
        for a, u in sorted(users.items()):
            if len(u) > 1:
                bad.append("%s: %s 0x%02x has %d users: %s" % (dtb, bus.path(), a, len(u), "; ".join(u)))
    # 3
    for ctl in nodes:
        if not any("pinctrl" in c for c in ctl.compat()):
            continue
        banks = {c.name[:-len("-gpio-bank")] for c in ctl.children if c.name.endswith("-gpio-bank")}
        for g in walk(ctl):
            if "samsung,pins" not in g.props:
                continue
            for pin in re.findall(r'"([^"]+)"', g.props["samsung,pins"]):
                bank = pin.rsplit("-", 1)[0]
                if bank not in banks:
                    bad.append("%s: %s/%s: pin %s: bank %s is not on this controller (banks: %s)"
                               % (dtb, ctl.path(), g.name, pin, bank, " ".join(sorted(banks))))
    return bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", required=True)
    ap.add_argument("--dtc", required=True)
    ap.add_argument("dtbs", nargs="+")
    a = ap.parse_args()
    unresolved = []
    dummies = scan_dummies(a.src, unresolved)
    print("dt-bus-check: %d fixed-address extra I2C clients in the source:" % len(dummies))
    for comps, addr, ow, where in dummies:
        print("  0x%02x by %s (%s)%s" % (addr, "/".join(comps) or "?", where,
                                        ", only without " + ow if ow else ""))
    # int13-fix r1 (Sol R1-S4): what the scan cannot check, listed, not hidden
    print("dt-bus-check: %d extra-client call(s) with a run-time address (not checked):" % len(unresolved))
    for u in unresolved:
        print("  " + u)
    bad = []
    for dtb in a.dtbs:
        found = check(os.path.basename(dtb), load(a.dtc, dtb), dummies)
        print("%s: %s" % (os.path.basename(dtb), "OK" if not found else "%d finding(s)" % len(found)))
        bad += found
    for b in bad:
        print("FAIL " + b)
    print("dt-bus-check: %d DTB(s), %d finding(s)" % (len(a.dtbs), len(bad)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
