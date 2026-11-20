#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Fuzz mm0a-eval.py (fix round 2): random truncations, splices, duplications, deletions,
reorderings and byte/digit corruptions of accepted captures.

  mm0a-eval-fuzz.py [--cases N] [--seed S] [--out DIR]

Bases: Sol R1's baseline fixture (subsys path) and a synthetic late-retry capture from
mm0a-eval-test.py; both PASS unmutated. Each mutated capture's sequenced frames are
classified against its base (independently of mm0a-eval.py):
  identical           the same frame line for every seq (other lines may differ)
  redundant-splice    plus extra copies that carry a splice marker or a corrupt byte, with
                      the same identity (prio, timestamp, flags) and a text before the
                      marker that is a prefix of the kept frame
  digit-substitution  a frame replaced by one of the same length differing only in digits
                      (a well-formed value change; undetectable from content alone)
  free-text-edit      a non-survey, non-vehicle frame edited in place (the evaluator only
                      hazard-scans those; undetectable from content alone)
  changed             anything else: a lost, added, conflicting or edited survey/vehicle frame
Invariants, every case: never PASS on "changed"; no exception; no case over 10 s
(SIGALRM); a 1 GiB address-space limit. The PASS counts of every class are reported.
A violating input is written to --out. Exit 1 on any violation.
"""
import argparse, collections, importlib.util, lzma, os, random, re, resource, signal, sys, time

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))


def load(name, file):
    spec = importlib.util.spec_from_file_location(name, os.path.join(HERE, file))
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


E = load("mm0a_eval", "mm0a-eval.py")
T = load("mm0a_eval_test", "mm0a-eval-test.py")
FRAMELINE = re.compile(rb"^[0-9]+,[0-9]+,[0-9]+,[^;]*;")
JUNK = [b"\x00", b"\xff\xfe", "٤٥".encode(), "²".encode(), b"\r", b";", b",", b"9" * 40,
        b"6,0,0,-;", b"L;11-19 ", b"WARN", b" ", b"=", b"-"]


def frame_set(data):
    return {l.rstrip(b"\r") for l in data.split(b"\n") if FRAMELINE.match(l.rstrip(b"\r"))}


# independent of mm0a-eval.py's own definitions
FRAME_FULL = re.compile(rb"^([0-9]+),([0-9]+),([0-9]+),([^;]*);(.*)$")
MARK = re.compile(rb"[0-9]+,[0-9]+,[0-9]+,[^;]*;|[LP];[!-~]|(?:SUBSYSTEM|DEVICE)=|[^\x20-\x7e]")
CRIT = (b"mmpd-survey:", b"crownlte-diag:", b"exynos9810-ufs 11120000.ufs", b"scsi host")
ORDER = ["identical", "redundant-splice", "digit-substitution", "free-text-edit", "changed"]


def frames_by_seq(data):
    out = {}
    for l in data.split(b"\n"):
        m = FRAME_FULL.match(l.rstrip(b"\r"))
        if m:
            out.setdefault(int(m.group(2)), set()).add(m.group(0))
    return out


def classify(base, data):
    """How the mutated capture's sequenced frames differ from its base (worst class)."""
    b, d = frames_by_seq(base), frames_by_seq(data)
    worst = 0
    for seq in set(b) | set(d):
        if seq not in b or seq not in d:
            return "changed"
        (bl,), vs = b[seq], d[seq]
        hdr = FRAME_FULL.match(bl).group(4)
        body = FRAME_FULL.match(bl).group(5)
        cls = 0
        clean = [v for v in vs if not MARK.search(FRAME_FULL.match(v).group(5))]
        if bl in vs:
            keep = bl
        elif len(clean) == 1 and len(clean[0]) == len(bl) and all(
                x == y or (48 <= x <= 57 and 48 <= y <= 57) for x, y in zip(clean[0], bl)):
            keep, cls = clean[0], 2
        elif len(clean) == 1 and not body.startswith(CRIT):
            keep, cls = clean[0], 3
        else:
            return "changed"
        kb = FRAME_FULL.match(keep)
        for v in vs - {keep}:
            vm = FRAME_FULL.match(v)
            mk = MARK.search(vm.group(5))
            if not mk or vm.group(1, 3, 4) != kb.group(1, 3, 4) or not kb.group(5).startswith(vm.group(5)[:mk.start()]):
                return "changed"
            cls = max(cls, 1)
        worst = max(worst, cls)
    return ORDER[worst]


def mutate(rng, data):
    lines = data.split(b"\n")
    op = rng.choice(["truncate", "delete", "duplicate", "splice", "swap", "junk", "digit", "cut", "move",
                     "dupframe-conflict", "flag", "vehicle"])
    if op == "vehicle":         # fix round 4 S17/S18: altered or added vehicle and summary records
        fl = [k for k, l in enumerate(lines) if FRAME_FULL.match(l)]
        top = max(int(FRAME_FULL.match(lines[k]).group(2)) for k in fl) if fl else 0
        kind = rng.choice(["hb-prefix", "space-prefix", "dup-timer", "restart-returned", "zero-ts", "stable-flip"])
        if kind == "hb-prefix":
            hb = [k for k in fl if b";crownlte-diag: alive " in lines[k]]
            if hb:
                k = rng.choice(hb)
                lines[k] = lines[k].replace(b"crownlte-diag: alive", rng.choice([b"crownlte-diag: livE",
                                                                               b"crownlte-diag: Alive"]))
        elif kind == "space-prefix":
            cd = [k for k in fl if b";crownlte-diag: " in lines[k]]
            if cd:
                k = rng.choice(cd)
                lines[k] = lines[k].replace(b";crownlte-diag: ", b"; crownlte-diag: ", 1)
        elif kind == "dup-timer":
            lines.append(b"14,%d,422287000,-;crownlte-diag: independent timer event=2 reason=1 errno=%d "
                         b"elapsed_ms=420000 clock_sample_valid=%d" % (top + 1, rng.choice([0, 5]), rng.choice([0, 1])))
        elif kind == "restart-returned":
            lines.append(b"14,%d,422287000,-;crownlte-diag: independent restart syscall returned errno=5; "
                         b"use physical fallback" % (top + 1))
        elif kind == "zero-ts" and fl:
            m = FRAME_FULL.match(lines[rng.choice(fl)])
            lines.append(b"%s,%s,0%s,%s;%s" % (m.group(1), m.group(2), m.group(3), m.group(4), m.group(5)))
        elif kind == "stable-flip":
            cand = [k for k in fl if b"mmpd-survey: candidate " in lines[k]]
            if cand:
                k = rng.choice(cand)
                l = lines[k]
                lines[k] = l.replace(b"stable=yes", b"stable=no") if b"stable=yes" in l else l.replace(b"stable=no", b"stable=yes")
        return b"\n".join(lines), op
    if op == "flag":            # fix round 3 P1: the kmsg header flag, in place or on an added copy
        fl = [k for k, l in enumerate(lines) if FRAME_FULL.match(l)]
        if fl:
            k = rng.choice(fl)
            m = FRAME_FULL.match(lines[k])
            new = b"%s,%s,%s,%s;%s" % (m.group(1), m.group(2), m.group(3),
                                       rng.choice([b"-", b"c", b"+", b"-,caller=T1"]), m.group(5))
            if rng.random() < 0.5:
                lines[k] = new
            else:
                lines.insert(rng.randrange(len(lines) + 1), new)
        return b"\n".join(lines), op
    n = len(lines)
    i, j = rng.randrange(n), rng.randrange(n)
    if op == "truncate":
        return data[:rng.randrange(len(data))], op
    if op == "delete":
        del lines[i]
    elif op == "duplicate":
        lines.insert(j, lines[i])
    elif op == "splice":
        a, b = lines[i], lines[j]
        lines[i] = a[:rng.randrange(len(a) + 1)] + b[rng.randrange(len(b) + 1):]
        if rng.random() < 0.5 and j != i:
            del lines[j]
    elif op == "swap":
        lines[i], lines[j] = lines[j], lines[i]
    elif op == "junk":
        l = lines[i]
        k = rng.randrange(len(l) + 1)
        lines[i] = l[:k] + rng.choice(JUNK) + l[k:]
    elif op == "digit":
        l = bytearray(lines[i])
        ds = [k for k, c in enumerate(l) if 48 <= c <= 57]
        if ds:
            l[rng.choice(ds)] = rng.choice(b"0123456789")
        lines[i] = bytes(l)
    elif op == "cut":
        a = rng.randrange(len(data))
        return data[:a] + data[min(len(data), a + rng.randrange(1, 400)):], op
    elif op == "move":
        a = rng.randrange(n)
        blk = lines[a:a + rng.randrange(1, 6)]
        del lines[a:a + len(blk)]
        k = rng.randrange(len(lines) + 1)
        lines[k:k] = blk
    elif op == "dupframe-conflict":
        fl = [k for k, l in enumerate(lines) if FRAMELINE.match(l)]
        if fl:
            k = rng.choice(fl)
            l = lines[k]
            hdr = FRAMELINE.match(l).group(0)
            body = bytearray(l[len(hdr):])
            if body:
                body[rng.randrange(len(body))] ^= 0x01
            lines.append(hdr + bytes(body))
    return b"\n".join(lines), op


class Timeout(Exception):
    pass


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cases", type=int, default=4000)
    ap.add_argument("--seed", type=int, default=20261119)
    ap.add_argument("--out", default="/tmp/mm0a-fuzz-violations")
    a = ap.parse_args()
    resource.setrlimit(resource.RLIMIT_AS, (1 << 30, 1 << 30))
    signal.signal(signal.SIGALRM, lambda *_: (_ for _ in ()).throw(Timeout()))
    bases = {
        "baseline(subsys)": lzma.open(os.path.join(HERE, "mm0a-fixtures", "baseline.bin.xz")).read(),
        "late-retry": T.build(T.survey_events(first="late_init") + T.vehicle_events()),
    }
    for name, b in bases.items():
        r = E.evaluate(b, "success", "fuzz", "pass", T.make_log(len(b)))["result"]
        if r != "PASS":
            sys.exit("base %s does not PASS (%s)" % (name, r))
    rng = random.Random(a.seed)
    stats = collections.Counter()
    ops = collections.Counter()
    viol, worst = [], 0.0
    for c in range(a.cases):
        bname = list(bases)[c % len(bases)]
        base = bases[bname]
        data, used = base, []
        for _ in range(rng.choice((1, 1, 2, 3))):
            data, op = mutate(rng, data)
            used.append(op)
        cls = classify(base, data)
        t0 = time.time()
        signal.alarm(10)
        try:
            res = E.evaluate(data, "success", "fuzz", "pass", T.make_log(len(data)))["result"]
        except Timeout:
            res = "HANG"
        except Exception as e:      # any crash is a violation
            res = "CRASH:%s" % type(e).__name__
        finally:
            signal.alarm(0)
        worst = max(worst, time.time() - t0)
        key = "%s/%s" % (res, cls)
        stats[key] += 1
        for op in used:
            ops[op] += 1
        if res.startswith(("HANG", "CRASH")) or (res == "PASS" and cls == "changed"):
            os.makedirs(a.out, exist_ok=True)
            path = os.path.join(a.out, "case-%05d.bin" % c)
            open(path, "wb").write(data)
            viol.append("%s %s %s %s" % (res, bname, used, path))
    print("mm0a-eval-fuzz: %d cases, seed %d, bases %s" % (a.cases, a.seed, list(bases)))
    print("mutations used: %s" % dict(sorted(ops.items())))
    for k in sorted(stats):
        print("  %-36s %d" % (k, stats[k]))
    print("slowest case %.3f s" % worst)
    for v in viol[:20]:
        print("VIOLATION %s" % v)
    print("mm0a-eval-fuzz: %s (%d violations)" % ("PASS" if not viol else "FAIL", len(viol)))
    return 1 if viol else 0


if __name__ == "__main__":
    sys.exit(main())
