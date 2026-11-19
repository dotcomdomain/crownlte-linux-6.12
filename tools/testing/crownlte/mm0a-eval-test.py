#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Host tests of mm0a-eval.py (mm0a brief section 8) on synthetic serial captures.

  mm0a-eval-test.py                       the synthetic cases (records made here,
                                          with the brief's section 5 formats)
  mm0a-eval-test.py --kernel F --expect R [--want S]...
                                          wrap the mmpd-survey lines the real driver
                                          printed in the host harness (mm0a-survey-test.sh)
                                          into a synthetic READY-only capture and
                                          require result R (and each text S in the report)

The vehicle records (UFS held, PID1, snapshot, heartbeats, deadline) use the texts of
the int16-sleepu-r7 capture. Each capture also carries console copies without the
frame header, L; logcat copies, kmsg dictionary lines and replayed frames with the
same seq, which the evaluator must ignore or deduplicate.
"""
import argparse, importlib.util, io, os, re, sys

sys.dont_write_bytecode = True

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("mm0a_eval", os.path.join(HERE, "mm0a-eval.py"))
E = importlib.util.module_from_spec(spec)
spec.loader.exec_module(E)
NAMES = E.NAMES
OFF = ("00000000", "00000000")
ON = ("0000000f", "0000000f")

HELD = "exynos9810-ufs 11120000.ufs: diagnostic first probe held for USB host"
PID1 = ("crownlte-diag: ROMRAM PID1 running; UFS first probe held for host handshake; "
        "PID1 never opens block devices")
SNAP = "crownlte-diag: UFS readiness snapshot complete; probe remains held"
ALIVE = ("crownlte-diag: alive elapsed_ms=%d deadline_s=420 USB stage=gadget-bound errno=0 "
         "udc=10c00000.dwc3 ready=%d probe_req=%d probe_ok=0 start_req=0 container=0 reaped=0 "
         "killed=0 cache=1000 sent=1000 cache_dropped=0 kmsg_lost=0 kernel=6.12.93-crownlte-diag+ "
         "ufs_stage=ok ufs_errno=0 sleep_ok=1")
TIMER = "crownlte-diag: independent timer event=2 reason=1 errno=0 elapsed_ms=%d clock_sample_valid=1"
DEAD = ("crownlte-diag: diagnostic deadline reached; independent child requesting default restart; "
        "physical fallback may be required")


def verdict(cs):
    return E.verdict_of(cs[0], cs[1])[:2]


def sample_lines(s, t_ms, phase, pidx, regs, decon="present"):
    """The section 5.2 records, as the kernel prints them."""
    vd = [verdict(r) for r in regs]
    raw = " ".join("%s:%s/%s" % (n, c, st) for n, (c, st) in zip(NAMES, regs))
    l1 = "mmpd-survey: s=%d part=1/2 t_ms=%d phase=%s pidx=%s dpu=%s decon_drv=%s raw=%s" % (
        s, t_ms, phase, pidx, vd[4][0], decon, raw)
    l2 = "mmpd-survey: s=%d part=2/2 verdict%s" % (
        s, "".join(" %s=%s%s" % (n, v, "!" * m) for n, (v, m) in zip(NAMES, vd)))
    return [l1, l2]


def summary_lines(samples, first_phase, periodic=8, stable_override=None):
    out = ["mmpd-survey: summary samples_logged=%d first_phase=%s periodic=%d"
           % (len(samples), first_phase, periodic)]
    vds = [[verdict(r) for r in regs] for _, regs in samples]
    for c in ("G2D", "MFC"):
        i = NAMES.index(c)
        vs = [v[i][0] for v in vds]
        st = "yes" if len(set(vs)) == 1 else "no"
        if stable_override:
            st = stable_override
        out.append("mmpd-survey: candidate %s verdicts=on:%d,off:%d,ind:%d stable=%s cfgmismatch_samples=%d"
                   % (c, vs.count("on"), vs.count("off"), vs.count("ind"), st, sum(v[i][1] for v in vds)))
    ch = []
    for s in range(1, len(samples)):
        for i, n in enumerate(NAMES):
            a, b = vds[s - 1][i][0], vds[s][i][0]
            if a != b:
                ch.append("%s:s%d=%s->s%d=%s@%d" % (n, s - 1, a, s, b, samples[s][0]))
    if not ch:
        out.append("mmpd-survey: changes part=1/1 total=0 none")
    p = max(1, -(-len(ch) // 8))
    for k in range(0, len(ch), 8):
        out.append("mmpd-survey: changes part=%d/%d total=%d %s" % (k // 8 + 1, p, len(ch), " ".join(ch[k:k + 8])))
    errs = sum(1 for _, regs in samples for r in regs for x in r if x.startswith("ERR"))
    out.append("mmpd-survey: done reads=%d errors=%d" % (32 * len(samples), errs))
    return out


def base_regs():
    r = [OFF] * 16
    r[NAMES.index("DCF")] = ON
    r[NAMES.index("DPU")] = ON
    return r


def survey_events(first="subsys", regs_fn=None, target=None):
    """(t_ms, msg) list of the kernel's survey records."""
    regs_fn = regs_fn or (lambda s: base_regs())
    ev = []
    if target is not None:
        return [(900, x) for x in target]
    if first == "subsys":
        ev.append((900, "mmpd-survey: pmu-target ok node=/soc@0/system-controller@14060000 res=0x14060000+0x10000 "
                        "compat=exynos9810-pmu clocks=no resets=no hwlocks=no via=device_node_to_regmap phase=subsys"))
        plan = [(900, "subsys", "-"), (2100, "late_init", "-")]
    else:
        ev.append((900, "mmpd-survey: pmu-regmap error=-517 phase=subsys retry=late_init"))
        ev.append((2100, "mmpd-survey: pmu-target ok node=/soc@0/system-controller@14060000 res=0x14060000+0x10000 "
                         "compat=exynos9810-pmu clocks=no resets=no hwlocks=no via=device_node_to_regmap "
                         "phase=late_init"))
        plan = [(2100, "late_init", "-")]
    plan += [(15000 + 15000 * i, "periodic", str(i)) for i in range(8)]
    samples = []
    for s, (t, ph, px) in enumerate(plan):
        regs = regs_fn(s)
        samples.append((t, regs))
        for l in sample_lines(s, t, ph, px, regs):
            ev.append((t, l))
    for l in summary_lines(samples, first):
        ev.append((120001, l))
    return ev


def vehicle_events(snap_ms=2194, deadline=True, probe_req_at=None, extra=()):
    ev = [(0, "Booting Linux on physical CPU 0x0000000000 [0x410fd051]"),
          (2185, HELD), (2188, PID1), (snap_ms, SNAP), (snap_ms, ALIVE % (2, 0, 0))]
    for k in range(1, 28):
        t = snap_ms + 15000 * k
        if t > 422000:
            break
        ev.append((t, ALIVE % (15000 * k, 1, 1 if probe_req_at and t >= probe_req_at else 0)))
    if deadline:
        ev += [(422286, TIMER % 420000), (422286, DEAD)]
    return ev + list(extra)


def build(events, console=True, logcat=True, replay=True, dict_lines=True, drop=None):
    """Capture bytes: frames sorted by time, with noise. drop(msg) -> True removes a frame."""
    evs = sorted(enumerate(events), key=lambda x: (x[1][0], x[0]))
    out, seq, frames = [], 0, []
    for _, (t, msg) in evs:
        prio = 14 if msg.startswith("crownlte-diag") else 6
        f = "%d,%d,%d,-;%s" % (prio, seq, t * 1000, msg)
        seq += 1
        if drop and drop(msg):
            continue
        frames.append(f)
        out.append(f)
        if dict_lines and "11120000.ufs" in msg:
            out += [" SUBSYSTEM=platform", " DEVICE=+platform:11120000.ufs"]
        if console:
            out.append(msg)
        if logcat:
            out.append("L;11-19 13:37:56.071     0     0 I " + msg)
    if replay:
        out += frames[:40]          # PID1 cache replayed after READY: same seqs again
    return ("\n".join(out) + "\n").encode()


def run(data, **kw):
    kw.setdefault("runner", "success")
    kw.setdefault("static", "pass")
    res = E.evaluate(data, kw["runner"], "test", kw["static"])
    buf = io.StringIO()
    E.report(res, buf)
    return res, buf.getvalue()


CASES = []


def case(name, expect, *want):
    def deco(fn):
        CASES.append((name, expect, want, fn))
        return fn
    return deco


@case("clean subsys run with console/logcat copies and replayed frames", "PASS",
      "candidate G2D verdicts=on:0,off:10,ind:0 stable=yes cfgmismatch_samples=0",
      "periodic observed: 8 of 8", "changes between observed samples: 0")
def _():
    return run(build(survey_events() + vehicle_events()))


@case("early lookup error, late retry succeeds (9 samples)", "PASS",
      "first_phase: late_init", "observed samples: [0, 1, 2, 3, 4, 5, 6, 7, 8]")
def _():
    return run(build(survey_events(first="late_init") + vehicle_events()))


@case("early lookup error, late retry final", "FAIL", "pmu-regmap error=-517 final")
def _():
    return run(build(survey_events(target=["mmpd-survey: pmu-regmap error=-517 phase=subsys retry=late_init",
                                           "mmpd-survey: pmu-regmap error=-517 phase=late_init final"])
                     + vehicle_events()))


@case("target rejected", "FAIL", "pmu-target rejected reason=clocks")
def _():
    return run(build(survey_events(target=["mmpd-survey: pmu-target rejected reason=clocks phase=subsys"])
                     + vehicle_events()))


@case("retry record captured but late record lost", "INCONCLUSIVE", "retry=late_init but no late record")
def _():
    ev = survey_events(first="late_init")
    return run(build(ev + vehicle_events(), drop=lambda m: "pmu-target ok" in m))


@case("capture gap: one part of pidx 3, both parts of pidx 5 lost", "PASS",
      "s=5 missing part=2/2", "periodic observed: 6 of 8", "cross-check of counts and changes limited")
def _():
    drop = lambda m: m.startswith("mmpd-survey: s=5 part=2/2") or m.startswith("mmpd-survey: s=7 ")
    return run(build(survey_events() + vehicle_events(), drop=drop))


@case("capture gap: 3 periodic samples lost", "INCONCLUSIVE", "only 5 of 8 periodic samples observed")
def _():
    drop = lambda m: re.match(r"mmpd-survey: s=(3|5|7) part=1/2", m)
    return run(build(survey_events() + vehicle_events(), drop=drop))


@case("capture ended after pidx 4 (no summary, no deadline)", "INCONCLUSIVE",
      "summary record missing", "done record missing", "independent timer event=2 record missing")
def _():
    ev = [e for e in survey_events() + vehicle_events() if e[0] <= 76000]
    return run(build(ev))


@case("s=0 lost", "INCONCLUSIVE", "s=0 not observed")
def _():
    return run(build(survey_events() + vehicle_events(), drop=lambda m: m.startswith("mmpd-survey: s=0 part=1/2")))


@case("CONFIG/STATUS mismatch: G2D STATUS on, CONFIG 0 (reported, PASS)", "PASS",
      "candidate G2D verdicts=on:10,off:0,ind:0 stable=yes cfgmismatch_samples=10", "on!")
def _():
    def regs(s):
        r = base_regs()
        r[NAMES.index("G2D")] = ("00000000", "0000000f")
        r[NAMES.index("MFC")] = ("0000000f", "00000000") if s >= 4 else OFF
        return r
    return run(build(survey_events(regs_fn=regs) + vehicle_events()))


@case("kernel verdict disagrees with its raw values", "FAIL", "kernel verdict on but raw gives off")
def _():
    ev = survey_events() + vehicle_events()
    ev = [(t, m.replace("G2D=off", "G2D=on") if m.startswith("mmpd-survey: s=4 part=2/2") else m) for t, m in ev]
    return run(build(ev))


@case("kernel omits the cfgmismatch mark", "FAIL", "kernel verdict off but raw gives off!")
def _():
    def regs(s):
        r = base_regs()
        r[NAMES.index("MFC")] = ("00000001", "00000000")
        return r
    ev = survey_events(regs_fn=regs) + vehicle_events()
    ev = [(t, m.replace("MFC=off!", "MFC=off") if m.startswith("mmpd-survey: s=2 part=2/2") else m) for t, m in ev]
    return run(build(ev))


@case("indeterminate STATUS (partial bits)", "PASS", "candidate MFC verdicts=on:0,off:0,ind:10 stable=yes")
def _():
    def regs(s):
        r = base_regs()
        r[NAMES.index("MFC")] = ("0000000f", "00000004")
        return r
    return run(build(survey_events(regs_fn=regs) + vehicle_events()))


@case("ERR read", "FAIL", "ERR read: IVA:ERR22/00000000")
def _():
    def regs(s):
        r = base_regs()
        if s == 6:
            r[NAMES.index("IVA")] = ("ERR22", "00000000")
        return r
    ev = survey_events(regs_fn=regs) + vehicle_events()
    return run(build(ev))


@case("all domains toggle every sample: 144 changes split into 18 lines of <= 900 bytes", "PASS",
      "changes between observed samples: 144")
def _():
    regs = lambda s: [ON if (s + i) % 2 else OFF for i in range(16)]
    ev = survey_events(regs_fn=regs) + vehicle_events()
    chl = [m for _, m in ev if m.startswith("mmpd-survey: changes")]
    assert len(chl) == 18 and all(len(m) <= 900 for m in chl), [len(m) for m in chl]
    assert sum(len(m) for m in chl) > 900
    return run(build(ev))


@case("change set split, one part lost", "INCONCLUSIVE", "changes parts missing: [7] of 18")
def _():
    regs = lambda s: [ON if (s + i) % 2 else OFF for i in range(16)]
    return run(build(survey_events(regs_fn=regs) + vehicle_events(),
                     drop=lambda m: m.startswith("mmpd-survey: changes part=7/18")))


@case("change set not split (one line > 900 bytes)", "FAIL", "(> 900)")
def _():
    regs = lambda s: [ON if (s + i) % 2 else OFF for i in range(16)]
    ev = survey_events(regs_fn=regs) + vehicle_events()
    chl = [m for _, m in ev if m.startswith("mmpd-survey: changes")]
    ents = [x for m in chl for x in m.split(" ")[4:]]
    big = "mmpd-survey: changes part=1/1 total=144 " + " ".join(ents)
    ev = [e for e in ev if not e[1].startswith("mmpd-survey: changes")] + [(120001, big)]
    return run(build(ev))


@case("change set with 9 entries on one line", "FAIL", "changes part=1 has 9 entries")
def _():
    regs = lambda s: [ON if (s + i) % 2 and i < 9 and s < 2 else OFF for i in range(16)]
    ev = survey_events(regs_fn=regs) + vehicle_events()
    chl = [m for _, m in ev if m.startswith("mmpd-survey: changes")]
    ents = [x for m in chl for x in m.split(" ")[4:]]
    tot = len(ents)
    lines = ["mmpd-survey: changes part=1/%d total=%d %s" % (2 if tot > 9 else 1, tot, " ".join(ents[:9]))]
    if tot > 9:
        lines.append("mmpd-survey: changes part=2/2 total=%d %s" % (tot, " ".join(ents[9:])))
    ev = [e for e in ev if not e[1].startswith("mmpd-survey: changes")] + [(120001, l) for l in lines]
    return run(build(ev))


@case("kernel stable= disagrees with the host (reported)", "PASS", "CROSS-CHECK MISMATCH: G2D: kernel stable=no")
def _():
    ev = survey_events() + vehicle_events()
    ev = [(t, m.replace("stable=yes", "stable=no")) for t, m in ev]
    return run(build(ev))


@case("unknown mmpd-survey record", "FAIL", "record outside section 5")
def _():
    return run(build(survey_events() + vehicle_events(extra=[(50000, "mmpd-survey: hello")])))


@case("duplicate sample record with a new seq", "FAIL", "second record for s=3 part=1/2")
def _():
    ev = survey_events() + vehicle_events()
    dup = [e for e in ev if e[1].startswith("mmpd-survey: s=3 part=1/2")]
    return run(build(ev + [(60000, dup[0][1])]))


@case("wrong pidx for a sample", "FAIL", "expected periodic pidx=2")
def _():
    ev = survey_events() + vehicle_events()
    ev = [(t, m.replace("pidx=2 ", "pidx=3 ") if m.startswith("mmpd-survey: s=4 part=1/2") else m) for t, m in ev]
    return run(build(ev))


@case("no periodic sample after the snapshot-complete record", "INCONCLUSIVE",
      "no observed periodic sample after the snapshot-complete record")
def _():
    return run(build(survey_events() + vehicle_events(snap_ms=130000)))


@case("UFS probe frame accepted", "FAIL", "UFS probe frame accepted")
def _():
    return run(build(survey_events() + vehicle_events(
        extra=[(4740, "crownlte-diag: UFS probe frame accepted; read-only guarded probe will start")])))


@case("heartbeat probe_req=1", "FAIL", "heartbeat probe_req=1")
def _():
    return run(build(survey_events() + vehicle_events(probe_req_at=200000)))


@case("UFS probe progress after the held record", "FAIL", "UFS probe progress after the held record")
def _():
    return run(build(survey_events() + vehicle_events(extra=[(5000, "scsi host0: ufshcd")])))


@case("fault frame", "FAIL", "fault frame: WARNING: CPU: 0 PID: 1")
def _():
    return run(build(survey_events() + vehicle_events(extra=[(30000, "WARNING: CPU: 0 PID: 1 at x.c:1")])))


@case("DEBUG: text is not a BUG: fault", "PASS")
def _():
    return run(build(survey_events() + vehicle_events(extra=[(30000, "foo DEBUG: bar")])))


@case("held-UFS record missing", "INCONCLUSIVE", "UFS held record missing")
def _():
    return run(build(survey_events() + vehicle_events(), drop=lambda m: m == HELD))


@case("deadline records missing", "INCONCLUSIVE", "deadline-reached record missing")
def _():
    return run(build(survey_events() + vehicle_events(deadline=False)))


@case("runner reports no success", "INCONCLUSIVE", "runner reported no success")
def _():
    return run(build(survey_events() + vehicle_events()), runner="fail")


@case("runner status not given", "INCONCLUSIVE", "runner status not given")
def _():
    return run(build(survey_events() + vehicle_events()), runner=None)


@case("static checks failed", "FAIL", "static checks failed")
def _():
    return run(build(survey_events() + vehicle_events()), static="fail")


@case("same seq, two different texts (corruption)", "INCONCLUSIVE", "seen with two different messages")
def _():
    data = build(survey_events() + vehicle_events())
    return run(data + b"6,5,1,-;something else\n")


def wrap_kernel(path):
    """Kernel harness output -> (t_ms, msg) events, timed by the samples' t_ms."""
    ev, t = [], 900
    for line in open(path):
        line = line.rstrip("\n")
        if not line.startswith("mmpd-survey:"):
            continue
        m = re.search(r" t_ms=(\d+) ", line)
        if m:
            t = int(m.group(1))
        ev.append((t, line))
    return ev


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--kernel")
    ap.add_argument("--expect")
    ap.add_argument("--want", action="append", default=[])
    ap.add_argument("-v", action="store_true")
    a = ap.parse_args()
    if a.kernel:
        res, txt = run(build(wrap_kernel(a.kernel) + vehicle_events()))
        ok = res["result"] == a.expect and all(w in txt for w in a.want)
        if a.v or not ok:
            sys.stdout.write(txt)
        print("%s  kernel %s: %s (want %s)" % ("ok  " if ok else "BAD ", os.path.basename(a.kernel),
                                              res["result"], a.expect))
        return 0 if ok else 1
    bad = 0
    for name, expect, want, fn in CASES:
        res, txt = fn()
        miss = [w for w in want if w not in txt]
        ok = res["result"] == expect and not miss
        print("%s  %-80s %s" % ("ok  " if ok else "BAD ", name, res["result"]))
        if not ok or a.v:
            print("      want %s, missing texts %s" % (expect, miss))
            print("      " + txt.replace("\n", "\n      "))
        bad += not ok
    print("mm0a-eval-test: %d cases, %d bad: %s" % (len(CASES), bad, "PASS" if not bad else "FAIL"))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
