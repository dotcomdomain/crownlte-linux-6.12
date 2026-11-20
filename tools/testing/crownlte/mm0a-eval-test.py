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

Default mode also runs Sol R1's reproduction fixtures (mm0a-fixtures/*.xz) and, if present,
the real int16-sleepu-r7 capture ($MM0A_R7). A want text starting with "!" must be absent.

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


def survey_events(first="subsys", regs_fn=None, target=None, times=None):
    """(t_ms, msg) list of the kernel's survey records; times overrides a sample's t_ms."""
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
        t = (times or {}).get(s, t)
        regs = regs_fn(s)
        samples.append((t, regs))
        for l in sample_lines(s, t, ph, px, regs):
            ev.append((t, l))
    for l in summary_lines(samples, first):
        ev.append((max(120001, samples[-1][0] + 1), l))
    return ev


def vehicle_events(snap_ms=2194, deadline=True, probe_req_at=None, extra=(), hb_until=422000,
                   ready_from=0, hb_mut=None, deadline_at=422286):
    ev = [(0, "Booting Linux on physical CPU 0x0000000000 [0x410fd051]"),
          (2185, HELD), (2188, PID1), (snap_ms, SNAP), (snap_ms, ALIVE % (2, 0, 0))]
    for k in range(1, 28):
        t = snap_ms + 15000 * k
        if t > hb_until:
            break
        hb = ALIVE % (15000 * k, 1 if t >= ready_from else 0, 1 if probe_req_at and t >= probe_req_at else 0)
        ev.append((t, hb_mut(hb) if hb_mut else hb))
    if deadline:
        ev += [(deadline_at, TIMER % 420000), (deadline_at, DEAD)]
    return ev + list(extra)


def build(events, console=True, logcat=True, replay=True, dict_lines=True, drop=None, mutate=None,
          extra_raw=b""):
    """Capture bytes: frames sorted by time, with noise. drop(msg) -> True removes a frame;
    mutate(msg) -> the text the capture shows for that frame (same seq)."""
    evs = sorted(enumerate(events), key=lambda x: (x[1][0], x[0]))
    out, seq, frames = [], 0, []
    for _, (t, msg) in evs:
        prio = 14 if msg.startswith("crownlte-diag") else 6
        f = "%d,%d,%d,-;%s" % (prio, seq, t * 1000, msg)
        seq += 1
        if drop and drop(msg):
            continue
        if mutate and mutate(msg) != msg:
            f = "%d,%d,%d,-;%s" % (prio, seq - 1, t * 1000, mutate(msg))
            out.append(f)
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
    return ("\n".join(out) + "\n").encode() + extra_raw


def make_log(n, total=None, opens=1, probe=False, drop=True, gone=True, done=None):
    """A capture.log as ready-capture.ps1 writes it (s1b-r5 format): one open from 0 bytes,
    READY, one drop at the phone's restart with the running total, the port gone, done."""
    total = n if total is None else total
    L = ["port COM4 at 1.4s",
         "port: Exception calling \"Open\" with \"0\" argument(s): \"The port 'COM4' does not exist.\" x30 (1.6s..33.3s)"]
    for i in range(opens):
        L.append("open COM4 at %.1fs (bytes so far %d)" % (33.3 + i, 0 if i == 0 else total // 2))
    L.append("READY sent at 33.3s")
    if probe:
        L.append("PROBE + ROMRAM-START sent at 33.8s")
    if drop:
        L += ["drop at 462.5s after %d bytes on this open (total %d): Exception calling \"Read\" with \"3\" "
              "argument(s): \"The I/O operation has been aborted because of either a thread exit or an "
              "application request." % (total, total), "\""]
    if gone:
        L.append("port: Exception calling \"Open\" with \"0\" argument(s): \"The port 'COM4' does not exist.\" "
                 "x44 (463.9s..470.0s)")
    L.append("done bytes=%d" % (total if done is None else done))
    return "\n".join(L) + "\n"


def run(data, **kw):
    kw.setdefault("runner", "success")
    kw.setdefault("static", "pass")
    kw.setdefault("version", "test")
    log = kw.get("log", "default")
    log = make_log(len(data)) if log == "default" else log
    res = E.evaluate(data, kw["runner"], kw["version"], kw["static"], log)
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


@case("early lookup error, late retry final", "FAIL", "pmu-regmap error=-517 phase=late_init final")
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


@case("R2 ruling: one part of pidx 3 and both parts of pidx 5 lost: never cleared", "INCONCLUSIVE",
      "s=5 missing part=2/2", "periodic observed: 6 of 8", "unexplained capture loss",
      "mandatory survey records absent", "p2/5 (fits seq")
def _():
    drop = lambda m: m.startswith("mmpd-survey: s=5 part=2/2") or m.startswith("mmpd-survey: s=7 ")
    return run(build(survey_events() + vehicle_events(), drop=drop))


@case("capture gap: 3 periodic samples lost", "INCONCLUSIVE", "only 5 of 8 periodic samples observed")  # noqa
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


@case("change set with 9 entries on one line", "FAIL", "record outside section 5: mmpd-survey: changes part=1/2")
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


@case("kernel stable= disagrees with the host (R4 S18: INCONCLUSIVE)", "INCONCLUSIVE",
      "CROSS-CHECK MISMATCH: G2D: kernel stable=no", "kernel summary contradicts the observed samples")
def _():
    ev = survey_events() + vehicle_events()
    ev = [(t, m.replace("stable=yes", "stable=no")) for t, m in ev]
    return run(build(ev))


@case("unknown mmpd-survey record", "FAIL", "record outside section 5")
def _():
    return run(build(survey_events() + vehicle_events(extra=[(50000, "mmpd-survey: hello")])))


@case("duplicate sample record with a new seq", "FAIL", "second p1/3 record")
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
      "no timed periodic sample after the snapshot-complete record")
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


# ---- fix round 1 (Sol R1 S1-S6) -------------------------------------------

def maxseq(data):
    return max(int(m.group(1)) for m in re.finditer(rb"^\d+,(\d+),", data, re.M))


@case("S1: spliced copy of a non-survey frame next to a clean one", "PASS",
      "seq 0: 2 copies; the clean one is consistent with the spliced ones; kept")
def _():
    return run(build(survey_events() + vehicle_events(),
                     extra_raw=b"6,0,0,-;Booting Linux on 14,3,2,-;tail of another frame\n"))


@case("S1/S9: two clean conflicting copies of a survey frame: lost, INCONCLUSIVE", "INCONCLUSIVE",
      "seq 10: content unresolved", "periodic observed: 7 of 8", "unexplained capture loss")
def _():
    regs = base_regs()
    regs[NAMES.index("G2D")] = ON
    other = sample_lines(2, 15000, "periodic", "0", regs)[0]
    return run(build(survey_events() + vehicle_events(), extra_raw=("6,10,15000000,-;%s\n" % other).encode()))


@case("S1: two copies of a heartbeat disagree: unaccounted loss", "INCONCLUSIVE",
      "unexplained capture loss, could conceal probe/start/fault evidence: seq 12")
def _():
    hb = (ALIVE % (15000, 1, 0)).replace("cache=1000", "cache=999")
    return run(build(survey_events() + vehicle_events(), extra_raw=("14,12,17194000,-;%s\n" % hb).encode()))


@case("S1/S9: survey frame spliced by the serial reader: lost, INCONCLUSIVE", "INCONCLUSIVE",
      "s=4 missing part=2/2", "content unresolved", "p2/4 (fits seq")
def _():
    mut = lambda m: m[:40] + "14,99,1,-;crownlte-diag: alive" if m.startswith("mmpd-survey: s=4 part=2/2") else m
    return run(build(survey_events() + vehicle_events(), mutate=mut))


@case("S1: probe text only in an unsequenced splice fragment", "FAIL",
      "probe/start text in an unsequenced line")
def _():
    return run(build(survey_events() + vehicle_events(),
                     extra_raw=b"xx crownlte-diag: UFS probe frame accepted; read-only guarded probe\n"))


@case("S1: capture does not start at seq 0", "INCONCLUSIVE", "unexplained capture loss, could conceal "
      "probe/start/fault evidence: seq 0 ")
def _():
    return run(build(survey_events() + vehicle_events(), drop=lambda m: m.startswith("Booting Linux")))


@case("S1: one heartbeat lost (1-frame gap, nothing to account it)", "INCONCLUSIVE",
      "unexplained capture loss", "held-state evidence incomplete")
def _():
    return run(build(survey_events() + vehicle_events(), drop=lambda m: "elapsed_ms=150000 " in m))


@case("S1: heartbeats stop at 200 s (no seq gap)", "INCONCLUSIVE", "held-state evidence incomplete",
      "->deadline")
def _():
    return run(build(survey_events() + vehicle_events(hb_until=200000)))


@case("S1: device-side kmsg loss counter, no seq gap", "INCONCLUSIVE", "device-side loss reported: kmsg_lost=3")
def _():
    return run(build(survey_events() + vehicle_events(hb_mut=lambda h: h.replace("kmsg_lost=0", "kmsg_lost=3"))))


@case("S2: heartbeat with a duplicate key (both 0)", "INCONCLUSIVE", "malformed heartbeat (duplicate keys ['probe_ok']")
def _():
    return run(build(survey_events() + vehicle_events(
        hb_mut=lambda h: h.replace("probe_ok=0", "probe_ok=0 probe_ok=0"))))


@case("S2: heartbeat with contradictory duplicate key", "FAIL", "heartbeat probe_req=1,0")
def _():
    return run(build(survey_events() + vehicle_events(
        hb_mut=lambda h: h.replace("probe_req=0", "probe_req=1 probe_req=0"))))


@case("S2: ready=1 only after the deadline", "INCONCLUSIVE", "is after the deadline records")
def _():
    return run(build(survey_events() + vehicle_events(ready_from=10 ** 9,
                                                      extra=[(423000, ALIVE % (420800, 1, 0))])))


@case("S2: deadline records before the survey completes", "INCONCLUSIVE",
      "is not after the survey's done record", "frame is 97812 ms after the PID1 frame")
def _():
    return run(build(survey_events() + vehicle_events(deadline_at=100000)))


@case("S2: held -> PID1 -> snapshot out of order", "INCONCLUSIVE", "out of order")
def _():
    ev = [(t, m) for t, m in survey_events() + vehicle_events() if m != HELD] + [(2190, HELD)]
    return run(build(ev))


@case("S2: a frame's kmsg timestamp steps back", "INCONCLUSIVE", "kmsg timestamps go backwards")
def _():
    data = build(survey_events() + vehicle_events())
    return run(data + ("6,%d,1000,-;late frame stamped early\n" % (maxseq(data) + 1)).encode())


@case("S2: survey t_ms disagrees with its frame timestamp", "INCONCLUSIVE", "but its frame is stamped")
def _():
    mut = lambda m: m.replace("t_ms=45000", "t_ms=48000") if m.startswith("mmpd-survey: s=4 part=1/2") else m
    ev = survey_events() + vehicle_events()
    return run(build([(t, mut(m)) for t, m in ev]))


@case("S3: periodic samples clustered after a long delay", "INCONCLUSIVE",
      "only 3 of 8 periodic samples observed within their time windows")
def _():
    return run(build(survey_events(times={s: 125000 + s for s in range(5, 10)}) + vehicle_events()))


@case("S3: one late periodic sample (7 timed)", "PASS", "not a timed sample")
def _():
    return run(build(survey_events(times={5: 63000}) + vehicle_events()))


@case("S3: periodic sample before its due time", "FAIL", "before its due time 75000")
def _():
    return run(build(survey_events(times={6: 70000}) + vehicle_events()))


@case("S3: summary totals short of the subsys path", "FAIL", "summary samples_logged=9 periodic=8")
def _():
    ev = [(t, m.replace("samples_logged=10", "samples_logged=9")) for t, m in survey_events() + vehicle_events()]
    return run(build(ev))


@case("S3: done reads short", "FAIL", "done reads=288; the subsys path completes with 320")
def _():
    ev = [(t, m.replace("reads=320", "reads=288")) for t, m in survey_events() + vehicle_events()]
    return run(build(ev))


@case("S5: pmu-target ok names another node", "FAIL", "expected /soc@0/system-controller@14060000")
def _():
    ev = [(t, m.replace("node=/soc@0/system-controller@14060000", "node=/soc@0/other"))
          for t, m in survey_events() + vehicle_events()]
    return run(build(ev))


@case("S5: change part count far out of range (rejected unparsed)", "FAIL", "record outside section 5")
def _():
    ev = [(t, "mmpd-survey: changes part=1/10000000 total=80000000 none" if m.startswith("mmpd-survey: changes")
           else m) for t, m in survey_events() + vehicle_events()]
    return run(build(ev))


@case("S5: change total above the late-retry maximum (128 in 16)", "FAIL", "changes part/total out of range")
def _():
    regs = lambda s: [ON if (s + i) % 2 else OFF for i in range(16)]
    ev = [(t, m.replace("/16 total=128", "/17 total=136")) for t, m in
          survey_events(first="late_init", regs_fn=regs) + vehicle_events()]
    return run(build(ev))


@case("S5: s= beyond the late-retry path", "FAIL", "s=9 beyond the 9 samples")
def _():
    ev = survey_events(first="late_init") + vehicle_events()
    extra = [(t + 1, m.replace("s=8 ", "s=9 ")) for t, m in ev if m.startswith("mmpd-survey: s=8 ")]
    return run(build(ev + extra))


@case("S12: Unicode digits in a survey record: not a kmsg frame body, lost", "INCONCLUSIVE", "content unresolved")
def _():
    ev = [(t, m.replace("t_ms=45000", "t_ms=\u0664\u0665000") if m.startswith("mmpd-survey: s=4 part=1/2") else m)
          for t, m in survey_events() + vehicle_events()]
    return run(build(ev))


@case("S12: a frame with a seq far beyond any boot", "INCONCLUSIVE", "frame seq 99999999 beyond")
def _():
    return run(build(survey_events() + vehicle_events(), extra_raw=b"6,99999999,1,-;x\n"))


@case("S13: duplicate change entry (same domain and from-sample)", "FAIL", "changes entry duplicated")
def _():
    def regs(s):
        r = base_regs()
        if s == 0:
            r[NAMES.index("G2D")] = ON
        return r
    ev = [(t, m.replace("total=1 G2D:s0=on->s1=off@2100", "total=2 G2D:s0=on->s1=off@2100 G2D:s0=on->s1=off@2100"))
          for t, m in survey_events(regs_fn=regs) + vehicle_events()]
    return run(build(ev))


# ---- fix round 4 (Sol R4 S17, S18, S19) -------------------------------------------------------

@case("S17: no capture log: the end of the capture is not established", "INCONCLUSIVE", "capture log not given")
def _():
    return run(build(survey_events() + vehicle_events()), log=None)


@case("S17: capture log total larger than the file (file truncated after the capture)", "INCONCLUSIVE",
      "the file is not the whole stream")
def _():
    d = build(survey_events() + vehicle_events())
    return run(d, log=make_log(len(d), total=len(d) + 4096))


@case("S17: capture log with two opens (reconnect mid-run)", "INCONCLUSIVE", "2 port opens")
def _():
    d = build(survey_events() + vehicle_events())
    return run(d, log=make_log(len(d), opens=2))


@case("S17: capture log ends by the capture timer (no drop)", "INCONCLUSIVE", "0 drops")
def _():
    d = build(survey_events() + vehicle_events())
    return run(d, log=make_log(len(d), drop=False))


@case("S17: capture log: the port did not go away", "INCONCLUSIVE", "no sign that COM4 went away")
def _():
    d = build(survey_events() + vehicle_events())
    return run(d, log=make_log(len(d), gone=False))


@case("S17: capture log shows PROBE sent", "FAIL", "the capture script sent PROBE/START")
def _():
    d = build(survey_events() + vehicle_events())
    return run(d, log=make_log(len(d), probe=True))


@case("S17: a middle heartbeat altered (alive -> alivE)", "INCONCLUSIVE", "heartbeat cadence")
def _():
    return run(build(survey_events() + vehicle_events(),
                     mutate=lambda m: m.replace("alive", "alivE") if "elapsed_ms=150000 " in m else m))


@case("S17: initial heartbeat missing its place right after the snapshot", "INCONCLUSIVE", "initial heartbeat")
def _():
    ev = [(t, m) for t, m in survey_events() + vehicle_events()] + [(2194, "something between")]
    ev.sort(key=lambda x: x[0])
    v = [e for e in ev if e[1] != "something between"]
    i = [k for k, e in enumerate(v) if e[1] == SNAP][0]
    v.insert(i + 1, (2194, "something between"))
    return run(build(v))


@case("S17: timer event=3 and a restart-returned record", "INCONCLUSIVE", "unexpected timer event=3",
      "restart-path record")
def _():
    return run(build(survey_events() + vehicle_events(extra=[
        (422287, "crownlte-diag: independent timer event=3 reason=1 errno=5 elapsed_ms=420001 clock_sample_valid=1"),
        (422287, "crownlte-diag: independent restart syscall returned errno=5; use physical fallback")])))


@case("S17: deadline-reached record twice", "INCONCLUSIVE", "deadline-reached record 2 times")
def _():
    return run(build(survey_events() + vehicle_events(extra=[(422290, DEAD)])))


@case("S23: unterminated tail '6,60' after a complete capture", "INCONCLUSIVE", "unterminated tail of 4 bytes")
def _():
    d = build(survey_events() + vehicle_events(), replay=False, console=False, logcat=False)
    return run(d + b"6,60")


@case("S23: unterminated sequenced record '... independent restart syscall retu'", "INCONCLUSIVE",
      "unterminated tail of")
def _():
    d = build(survey_events() + vehicle_events(), replay=False, console=False, logcat=False)
    return run(d + b"14,60,422296000,-;crownlte-diag: independent restart syscall retu")


@case("S24: READY sent after the drop", "INCONCLUSIVE", "no READY sent between the open and the drop")
def _():
    d = build(survey_events() + vehicle_events())
    L = make_log(len(d)).splitlines()
    L.remove("READY sent at 33.3s")
    L.insert(-1, "READY sent at 470.1s")
    return run(d, log="\n".join(L) + "\n")


@case("S24: only unrelated 'does not exist' text after the drop", "INCONCLUSIVE", "no sign that COM4 went away")
def _():
    d = build(survey_events() + vehicle_events())
    L = [l for l in make_log(len(d)).splitlines() if "x44" not in l]
    L.insert(-1, "capture state file does not exist")
    return run(d, log="\n".join(L) + "\n")


@case("S24: a different COM port went away", "INCONCLUSIVE", "no sign that COM4 went away")
def _():
    d = build(survey_events() + vehicle_events())
    return run(d, log=make_log(len(d)).replace("'COM4' does not exist.\" x44", "'COM9' does not exist.\" x44"))


@case("S24: an additive PROBE=0 diagnostic is not a PROBE send", "PASS", "!sent PROBE/START")
def _():
    d = build(survey_events() + vehicle_events())
    L = make_log(len(d)).splitlines()
    L.insert(4, "diag: PROBE=0 START=0 (READY-only)")
    return run(d, log="\n".join(L) + "\n")


@case("S24: an explicit PROBE send record", "FAIL", "the capture script sent PROBE/START")
def _():
    d = build(survey_events() + vehicle_events())
    return run(d, log=make_log(len(d), probe=True))


@case("S19: a 180 KB sequenced digit line is rejected quickly", "INCONCLUSIVE", "frame line of")
def _():
    import time
    t0 = time.time()
    r = run(build(survey_events() + vehicle_events(), extra_raw=b"6,0,0,-;" + b"9" * 180000 + b"\n"))
    assert time.time() - t0 < 5, time.time() - t0
    return r


@case("S18: a zero-prefixed timestamp copy is a malformed header", "INCONCLUSIVE", "malformed frame header")
def _():
    return run(build(survey_events() + vehicle_events(), extra_raw=b"6,0,00,-;Booting Linux\n"))


def _mfc_interval(s):
    r = base_regs()
    if s in (4, 5):
        r[NAMES.index("MFC")] = ON
    return r


@case("S6: transition across a missing sample: observation interval, kernel chain consistent", "INCONCLUSIVE",
      "(observation interval s4..s6)", "!CROSS-CHECK MISMATCH")
def _():
    return run(build(survey_events(regs_fn=_mfc_interval) + vehicle_events(),
                     drop=lambda m: m.startswith("mmpd-survey: s=5 ")))


@case("S6: kernel change chain inconsistent with the observations (reported)", "INCONCLUSIVE",
      "CROSS-CHECK MISMATCH: MFC s4->s6: kernel chain broken at s5")
def _():
    ev = [(t, m.replace("MFC:s5=on->s6=off", "MFC:s5=ind->s6=off"))
          for t, m in survey_events(regs_fn=_mfc_interval) + vehicle_events()]
    return run(build(ev, drop=lambda m: m.startswith("mmpd-survey: s=5 ")))


@case("S6: kernel change entry contradicts an adjacent observed pair (R4 S18: INCONCLUSIVE)", "INCONCLUSIVE",
      "CROSS-CHECK MISMATCH: MFC s3->s4")
def _():
    ev = [(t, m.replace("MFC:s3=off->s4=on@45000", "MFC:s3=off->s4=on@45001"))
          for t, m in survey_events(regs_fn=_mfc_interval) + vehicle_events()]
    return run(build(ev))


# Sol R1 reproduction fixtures (/mnt/ssd/sol-mm0a-r1, xz-compressed in mm0a-fixtures/):
# (file, run() overrides, expected result, texts the report must contain)
FIXTURES = [
    ("baseline.bin", {}, "PASS", ["capture gaps: none"]),
    ("bad-target-name.bin", {}, "FAIL", ["node=/different"]),
    ("changes-memory.bin", {}, "FAIL", ["record outside section 5"]),
    ("contradictory-duplicate-probe.bin", {}, "FAIL", ["probe/start frame (one of 2 conflicting copies)"]),
    ("deadline-before-survey.bin", {}, "INCONCLUSIVE", ["is not after the survey's done record"]),
    ("early-actual-timer.bin", {}, "INCONCLUSIVE", ["kmsg timestamps go backwards"]),
    ("hidden-probe-in-gap.bin", {}, "INCONCLUSIVE", ["unexplained capture loss"]),
    ("last-heartbeats-missing.bin", {}, "INCONCLUSIVE", ["held-state evidence incomplete"]),
    ("lost-counters-detected-no-seq.bin", {}, "INCONCLUSIVE", ["device-side loss reported"]),
    ("missing-three.bin", {}, "INCONCLUSIVE", ["only 5 of 8"]),
    ("missing-two.bin", {}, "INCONCLUSIVE", ["unexplained capture loss", "mandatory survey records absent"]),
    ("no-runner-version.bin", {"version": None}, "INCONCLUSIVE", ["runner version not recorded"]),
    ("oversized-changes.bin", {}, "FAIL", ["record outside section 5"]),
    ("periodics-all-at-15s.bin", {}, "FAIL", ["before its due time"]),
    ("ready-counter-duplicate.bin", {}, "FAIL", ["heartbeat probe_req=1,0", "malformed heartbeat"]),
    ("ready-only-after-deadline.bin", {}, "INCONCLUSIVE", ["is after the deadline records"]),
    ("six-samples-only-kernel-summary.bin", {}, "FAIL",
     ["summary samples_logged=8 periodic=6", "done reads=256"]),
    ("two-errors-actual-negative-metadata.bin", {"runner": "fail", "static": "fail"}, "FAIL",
     ["static checks failed", "runner reported no success"]),
    ("r5-serial-ready.bin", {"runner": None, "static": None}, "INCONCLUSIVE", ["no pmu-target ok record"]),
    # Sol R2 reproductions (/mnt/ssd/sol-mm0a-r2, repro-eval.py), stored as r2-<name>.bin.xz
    ("r2-sample-gap-too-early.bin", {}, "INCONCLUSIVE",
     ["unexplained capture loss", "p1/3 (no eligible slot)", "p2/3 (no eligible slot)"]),
    ("r2-sample-no-gap-elsewhere.bin", {}, "INCONCLUSIVE", ["p1/3 (no eligible slot)"]),
    ("r2-sample-with-no-gap.bin", {}, "INCONCLUSIVE", ["p1/3 (no eligible slot)"]),
    ("r2-noncritical-splice.bin", {}, "INCONCLUSIVE", ["seq 12: content unresolved", "unexplained capture loss"]),
    ("r2-preheld-seq-gap.bin", {}, "INCONCLUSIVE",
     ["unexplained capture loss, could conceal probe/start/fault evidence: seq 0 "]),
    ("r2-unsequenced-ufs-progress.bin", {}, "FAIL", ["UFS probe progress text in an unsequenced line"]),
    ("r2-periodic-dash.bin", {}, "FAIL", ["s=2 phase=periodic pidx=-, expected periodic pidx=0"]),
    ("r2-unicode-heartbeat.bin", {}, "INCONCLUSIVE", ["seq 12: content unresolved", "unexplained capture loss"]),
    ("r2-wide-timer.bin", {}, "INCONCLUSIVE", ["frame line of 4608 bytes", "independent timer event=2 record missing"]),
    ("r2-malformed-timer-validity.bin", {}, "INCONCLUSIVE", ["clock_sample_valid=10"]),
    ("r2-large-seq.bin", {}, "INCONCLUSIVE", ["malformed frame header"]),
    ("r2-duplicate-transition.bin", {}, "FAIL", ["changes entry duplicated: G2D:s0=on->s1=off@2100"]),
    # fix round 3 P1: copy identity includes the kmsg flag and every header field
    ("r3-flag-conflict-survey.bin", {}, "INCONCLUSIVE",
     ["seq 16: content unresolved (2 copies, 1 clean)", "p1/4 (fits seq 16)"]),
    ("r3-flag-conflict-heartbeat.bin", {}, "INCONCLUSIVE", ["seq 40: content unresolved", "unexplained capture loss"]),
    ("r3-flag-splice.bin", {}, "INCONCLUSIVE", ["seq 16: content unresolved"]),
    ("r3-field-conflict.bin", {}, "INCONCLUSIVE", ["seq 16: content unresolved"]),
    ("r3-flag-c-on-survey-all-copies.bin", {}, "INCONCLUSIVE", ["seq 16: content unresolved (1 copies, 0 clean)"]),
    ("r3-flag-consistent-continuation.bin", {}, "PASS", ["capture gaps: none"]),
    # Sol R4 reproductions (/mnt/ssd/sol-mm0a-r4), as r4-<name>.bin.xz
    ("r4-initial-heartbeat-prefix-altered.bin", {}, "INCONCLUSIVE", ["heartbeat cadence", "initial heartbeat"]),
    ("r4-initial-heartbeat-whitespace-prefixed.bin", {}, "INCONCLUSIVE", ["text not at the start of the record"]),
    ("r4-duplicate-invalid-deadline-timer.bin", {}, "INCONCLUSIVE",
     ["timer event=2 recorded 2 times", "errno=5 clock_sample_valid=0"]),
    ("r4-restart-returned.bin", {}, "INCONCLUSIVE", ["restart-path record", "unexpected timer event=3"]),
    ("r4-candidate-stable-altered.bin", {}, "INCONCLUSIVE", ["kernel summary contradicts the observed samples"]),
    ("r4-timestamp-zero-prefixed-copy.bin", {}, "INCONCLUSIVE", ["malformed frame header"]),
    ("r4-long-record.bin", {}, "INCONCLUSIVE", ["frame line of 180008 bytes"]),
    ("r4-truncated-trailing-timer.bin", {"log": None}, "INCONCLUSIVE", ["capture log not given"]),
    ("r4-truncated-trailing-timer.bin", {"log": "bigger"}, "INCONCLUSIVE", ["the file is not the whole stream"]),
    # documented residual: a valid-looking single-copy value change (bits 31..4 of a raw register) is
    # not detectable from the capture alone; it needs independent capture-integrity evidence
    ("r4-sample-raw-upper-nibble-altered.bin", {}, "PASS", ["capture gaps: none"]),
    # the real s1b-r5 capture with its own capture.log: the boundary rules accept a real log
    ("r5-serial-ready.bin", {"runner": None, "static": None, "log": "r5-capture.log"}, "INCONCLUSIVE",
     ["no pmu-target ok record", "!capture log"]),
]
R7 = os.environ.get("MM0A_R7", "/mnt/ssd/mm0a-tools/r7-serial-ready.bin")
R7_WANT = ["UFS probe frame accepted", "unexplained capture loss", "heartbeat probe_req=1"]


def kw_name(kw):
    return ", ".join("%s=%s" % (k, "<log>" if k == "log" and v else v) for k, v in sorted(kw.items()))


# S22: a capture.log and its serial capture from the patched READY-only capture script (capture
# agent, capture-loss-ready-capture.patch revision 2; fake-port run shaped like s1b-r5, the stream is
# baseline.bin). The evaluator's grammar is unchanged: the patch adds only "capx: " lines, which the
# capture-log parser ignores. Required fixtures: a missing pair is a failure, not a skip. If the
# patch's log format changes in review, the capture agent regenerates the pair.
PATCHED_LOG, PATCHED_BIN = "patched-capture.log.xz", "patched-serial-ready.bin.xz"


def patched_runs(d):
    import lzma
    lp, bp = os.path.join(d, PATCHED_LOG), os.path.join(d, PATCHED_BIN)
    if not (os.path.exists(lp) and os.path.exists(bp)):
        miss = "S22 fixtures missing in %s (%s, %s)" % (d, PATCHED_LOG, PATCHED_BIN)
        return [("S22: patched READY-only capture.log fixtures present", "PRESENT", [],
                 lambda: ({"result": "MISSING"}, miss + "\n"))]
    pl = lzma.open(lp).read().decode("utf-8", "replace")
    pb = lzma.open(bp).read()
    base = lzma.open(os.path.join(d, "baseline.bin.xz")).read()
    lines = pl.splitlines(True)
    ready = [i for i, l in enumerate(lines) if l.startswith("READY sent at ")]
    drop = [i for i, l in enumerate(lines) if l.startswith("drop at ")]

    def edit(f):
        return lambda: run(pb, log="".join(f(list(lines))))

    def no_capx(L):
        return [l for l in L if not l.startswith("capx: ")]

    def add_probe(L):
        return L[:ready[0] + 1] + ["PROBE sent at 1.8s\n"] + L[ready[0] + 1:]

    def ready_after_drop(L):
        r = L.pop(ready[0])
        return L[:drop[0]] + [r] + L[drop[0]:]   # drop index shifts down by one after the pop

    def other_port_gone(L):
        return [l.replace("The port 'COM4'", "The port 'COM5'") if i > drop[0] else l for i, l in enumerate(L)]

    def stream_same():
        same = pb == base
        return ({"result": "SAME" if same else "DIFFERENT"},
                "patched serial capture %d bytes, baseline.bin %d bytes\n" % (len(pb), len(base)))

    return [
        ("S22: patched serial capture is baseline.bin byte for byte", "SAME", [], stream_same),
        ("S22: patched READY-only capture.log + its serial capture", "PASS",
         ["capture gaps: none", "!capture log:", "!capture log not given"], lambda: run(pb, log=pl)),
        ("S22: same, its capx: diagnostic lines removed", "PASS",
         ["capture gaps: none", "!capture log:"], edit(no_capx)),
        ("S22: same, a PROBE send record added after READY", "FAIL",
         ["capture log: the capture script sent PROBE/START"], edit(add_probe)),
        ("S22: same, READY moved after the drop", "INCONCLUSIVE",
         ["capture log: no READY sent between the open and the drop"], edit(ready_after_drop)),
        ("S22: same, a different port missing after the drop", "INCONCLUSIVE",
         ["capture log: no sign that COM4 went away after the drop"], edit(other_port_gone)),
    ]


def fixture_runs(d):
    import lzma
    runs = []
    for f, kw, exp, want in FIXTURES:
        data = lzma.open(os.path.join(d, f + ".xz")).read()
        kw = dict(kw)
        if kw.get("log") == "bigger":
            kw["log"] = make_log(len(data), total=len(data) + 4096)
        elif kw.get("log", "default") not in ("default", None):
            kw["log"] = lzma.open(os.path.join(d, kw["log"] + ".xz")).read().decode("utf-8", "replace")
        runs.append(("fixture " + f + (" (%s)" % kw_name(kw) if kw else ""), exp, want,
                     lambda data=data, kw=kw: run(data, **kw)))
    runs += patched_runs(d)
    if os.path.exists(R7):
        runs.append(("real capture int16-sleepu-r7 (probe+start run)", "FAIL", R7_WANT,
                     lambda: run(open(R7, "rb").read())))
    else:
        print("skip  real capture int16-sleepu-r7: %s not present" % R7)
    return runs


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
    ap.add_argument("--fixtures", default=os.path.join(HERE, "mm0a-fixtures"))
    a = ap.parse_args()
    if a.kernel:
        res, txt = run(build(wrap_kernel(a.kernel) + vehicle_events()))
        ok = res["result"] == a.expect and all((w[1:] not in txt) if w.startswith("!") else (w in txt)
                                               for w in a.want)
        if a.v or not ok:
            sys.stdout.write(txt)
        print("%s  kernel %s: %s (want %s)" % ("ok  " if ok else "BAD ", os.path.basename(a.kernel),
                                              res["result"], a.expect))
        return 0 if ok else 1
    bad = 0
    runs = CASES + fixture_runs(a.fixtures)
    for name, expect, want, fn in runs:
        res, txt = fn()
        miss = [w for w in want if (w[1:] in txt if w.startswith("!") else w not in txt)]
        ok = expect in ("ANY", res["result"]) and not miss
        print("%s  %-80s %s" % ("ok  " if ok else "BAD ", name, res["result"]))
        if not ok or a.v:
            print("      want %s, missing texts %s" % (expect, miss))
            print("      " + txt.replace("\n", "\n      "))
        bad += not ok
    print("mm0a-eval-test: %d cases (%d synthetic, %d fixture/real), %d bad: %s"
          % (len(runs), len(CASES), len(runs) - len(CASES), bad, "PASS" if not bad else "FAIL"))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
