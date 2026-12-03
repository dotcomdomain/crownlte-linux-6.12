#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Compare two idle-snapshot.sh files (4.9 or 6.12) over the time between them.

Prints, per CPU and per cluster, the numbers the 6.12 idle-stats self-test
(drivers/cpuidle/crownlte-idle-stats.c) prints, as far as an unrooted phone
shows them:

  cpuN: idle P% entries E/s | <state> R/s res P% avg U us ...
  cpuN irqs/s: total T timer A ipi I dev D | top rows (name rate)

"entries" (cpuidle usage deltas) are idle exits, i.e. the kernel self-test's
"wakes". Interrupt rates count every interrupt, as the self-test's
"cpuN irqs:"/"devirqs:" lines do; only the kernel self-test can tell which
interrupt ended an idle period and which timer function ran.
Timer rows: arch_timer (6.12 per-CPU tick), mct_tick* (4.9 per-CPU MCT),
"Timer broadcast" IPI (6.12 broadcast wakes of C2 cores).
"""
import re
import sys


def parse(path):
    snap = {"idle": {}, "irq": {}, "uptime": None, "info": []}
    in_irq = False
    ncpu = 0
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.rstrip("\n")
            if line.startswith("## uptime "):
                snap["uptime"] = float(line.split()[2])
            elif line.startswith("## idle "):
                p = line.split()
                # ## idle cpuN stateK name usage time above below
                cpu, st, name = int(p[2][3:]), p[3], p[4]
                usage, t = int(p[5]), int(p[6])
                above = int(p[7]) if len(p) > 7 and p[7].isdigit() else None
                below = int(p[8]) if len(p) > 8 and p[8].isdigit() else None
                snap["idle"][(cpu, st)] = (name, usage, t, above, below)
            elif line.startswith("## interrupts"):
                in_irq = True
            elif line.startswith("## "):
                snap["info"].append(line[3:])
            elif in_irq:
                if not ncpu:
                    ncpu = len(re.findall(r"CPU\d+", line))
                    continue
                m = re.match(r"\s*([^:\s]+):\s*(.*)$", line)
                if not m:
                    continue
                key, rest = m.group(1), m.group(2).split()
                counts = []
                for tok in rest[:ncpu]:
                    if not tok.isdigit():
                        break
                    counts.append(int(tok))
                if len(counts) != ncpu:
                    continue
                desc = " ".join(rest[ncpu:])
                snap["irq"][key] = (counts, desc)
    snap["ncpu"] = ncpu
    return snap


def irq_class(key, desc):
    d = desc.lower()
    if key.startswith("IPI"):
        return "timer" if "timer broadcast" in d else "ipi"
    if "arch_timer" in d or "mct_tick" in d:
        return "timer"
    return "dev"


def short(key, desc):
    if key.startswith("IPI"):
        return "IPI " + re.sub(r"\s+interrupts?$", "", desc)
    words = desc.split()
    return "%s:%s" % (key, words[-1] if words else "?")


def main():
    if len(sys.argv) != 3:
        sys.exit("usage: idle-compare.py <first snapshot> <second snapshot>")
    a, b = parse(sys.argv[1]), parse(sys.argv[2])
    dt = b["uptime"] - a["uptime"]
    if dt <= 0:
        sys.exit("second snapshot is not later than the first")
    for line in b["info"]:
        print("# " + line)
    print("# window %.1f s" % dt)
    cpus = sorted({c for c, _ in b["idle"]} | set(range(b["ncpu"])))
    for cpu in cpus:
        states = sorted(s for c, s in b["idle"] if c == cpu)
        idle_us, entries, parts = 0, 0, []
        for st in states:
            name, u1, t1, ab1, be1 = b["idle"][(cpu, st)]
            _, u0, t0, ab0, be0 = a["idle"].get((cpu, st), (name, u1, t1, ab1, be1))
            du, dtu = u1 - u0, t1 - t0
            idle_us += dtu
            entries += du
            extra = ""
            if ab1 is not None and ab0 is not None:
                extra = " above %d below %d" % (ab1 - ab0, be1 - be0)
            parts.append("[%s %.1f/s res %.1f%% avg %d us%s]" % (
                name, du / dt, dtu / dt / 1e4, dtu // du if du else 0, extra))
        print("cpu%d: idle %.1f%% entries %.1f/s | %s" % (
            cpu, idle_us / dt / 1e4, entries / dt, " ".join(parts)))
    for cpu in range(b["ncpu"]):
        cls = {"timer": 0, "ipi": 0, "dev": 0}
        rows = []
        for key, (c1, desc) in b["irq"].items():
            c0 = a["irq"].get(key, ([0] * b["ncpu"], desc))[0]
            d = c1[cpu] - c0[cpu]
            if d <= 0:
                continue
            cls[irq_class(key, desc)] += d
            rows.append((d, short(key, desc)))
        rows.sort(reverse=True)
        tot = sum(cls.values())
        print("cpu%d irqs/s: total %.1f timer %.1f ipi %.1f dev %.1f | %s" % (
            cpu, tot / dt, cls["timer"] / dt, cls["ipi"] / dt, cls["dev"] / dt,
            " ".join("%s %.1f" % (n, d / dt) for d, n in rows[:10])))


if __name__ == "__main__":
    main()
