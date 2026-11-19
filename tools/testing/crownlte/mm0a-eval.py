#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""MM0a host evaluation of serial-ready.bin (mm0a brief section 8).

Usage:
  mm0a-eval.py serial-ready.bin [--runner success|fail] [--runner-version V]
               [--static pass|fail] [--json OUT]

Only sequenced kmsg frames count: lines matching ^<prio>,<seq>,<us>,[^;]*; then the
message. Frames are deduplicated by seq; console copies without the header and L;
logcat copies are ignored. Prints the host-computed results and a last line
"mm0a-eval: RESULT=<PASS|INCONCLUSIVE|FAIL>"; exit status 0/2/1.

--runner and --static are outside the capture: the trial runner's status (item 7)
and the static checks (forbidden-call grep and section 6 DT checks, item 9). Not
given means not established, so the result is at best INCONCLUSIVE.
"""
import argparse, json, re, sys

NAMES = ["AUD", "DCF", "DCPOST", "DCRD", "DPU", "DSPM", "DSPS", "G2D", "G3D",
         "ISPPRE", "ISPHQ", "ISPLP", "IVA", "MFC", "VTS", "CHUB"]
DPU = NAMES.index("DPU")
CANDIDATES = ("G2D", "MFC")
PERIODIC = 8
LINE_MAX = 900
DEADLINE_MS = 420000
DEADLINE_TOL_MS = 5000

FRAME = re.compile(r"^(\d+),(\d+),(\d+),[^;]*;(.*)$")
PFX = "mmpd-survey:"
REG = r"(?:[0-9a-f]{8}|ERR-?\d+)"
R_OK = re.compile(r"^mmpd-survey: pmu-target ok node=(\S+) res=(0x[0-9a-f]+)\+(0x[0-9a-f]+) "
                  r"compat=exynos9810-pmu clocks=(no|yes) resets=(no|yes) hwlocks=(no|yes) "
                  r"via=device_node_to_regmap phase=(subsys|late_init)$")
R_REJ = re.compile(r"^mmpd-survey: pmu-target rejected reason=(compat|res|clocks|resets|hwlocks|phandle) "
                   r"phase=(subsys|late_init)$")
R_RETRY = re.compile(r"^mmpd-survey: pmu-regmap error=(-?\d+) phase=subsys retry=late_init$")
R_FINAL = re.compile(r"^mmpd-survey: pmu-regmap error=(-?\d+) phase=late_init final$")
R_P1 = re.compile(r"^mmpd-survey: s=(\d+) part=1/2 t_ms=(\d+) phase=(subsys|late_init|periodic) "
                  r"pidx=([0-7]|-) dpu=(on|off|ind) decon_drv=(present|absent|nodev) raw=(.*)$")
R_RAW = re.compile(r"^([A-Z0-9]+):(%s)/(%s)$" % (REG, REG))
R_P2 = re.compile(r"^mmpd-survey: s=(\d+) part=2/2 verdict((?: [A-Z0-9]+=(?:on|off|ind)!?)+)$")
R_SUM = re.compile(r"^mmpd-survey: summary samples_logged=(\d+) first_phase=(subsys|late_init) "
                   r"periodic=(\d+)$")
R_CAND = re.compile(r"^mmpd-survey: candidate (G2D|MFC) verdicts=on:(\d+),off:(\d+),ind:(\d+) "
                    r"stable=(yes|no) cfgmismatch_samples=(\d+)$")
R_CHG = re.compile(r"^mmpd-survey: changes part=(\d+)/(\d+) total=(\d+)( none|(?: \S+)+)$")
R_CHG1 = re.compile(r"^([A-Z0-9]+):s(\d+)=(on|off|ind)->s(\d+)=(on|off|ind)@(\d+)$")
R_DONE = re.compile(r"^mmpd-survey: done reads=(\d+) errors=(\d+)$")

M_UFS_HELD = "exynos9810-ufs 11120000.ufs: diagnostic first probe held for USB host"
M_PID1 = "crownlte-diag: ROMRAM PID1 running; UFS first probe held for host handshake"
M_SNAP = "crownlte-diag: UFS readiness snapshot complete; probe remains held"
M_PROBE = "crownlte-diag: UFS probe frame accepted"
M_START = "crownlte-diag: ROMRAM start frame accepted"
M_ALIVE = "crownlte-diag: alive "
M_TIMER = re.compile(r"^crownlte-diag: independent timer event=2 reason=1 .*\belapsed_ms=(\d+)\b")
M_DEADLINE = "crownlte-diag: diagnostic deadline reached; independent child requesting default restart"
FAULTS = re.compile(r"Unhandled fault|\bSError|Internal error|\bWARNING:|\bBUG:")
UFS_PROGRESS = re.compile(r"scsi host\d+: ufshcd|UFS probe bind|ufshcd|11120000\.ufs")


def verdict_of(cfg, sta):
    """(verdict, cfgmismatch, err) from raw strings."""
    if cfg.startswith("ERR") or sta.startswith("ERR"):
        return "ind", False, True
    c, s = int(cfg, 16) & 0xf, int(sta, 16) & 0xf
    if s == 0xf:
        return "on", c != 0xf, False
    if s == 0:
        return "off", c != 0, False
    return "ind", False, False


class Eval:
    def __init__(self):
        self.fail, self.inc, self.notes = [], [], []

    def F(self, m):
        self.fail.append(m)

    def I(self, m):
        self.inc.append(m)

    def N(self, m):
        self.notes.append(m)


def read_frames(data, ev):
    frames = {}
    for raw in data.split(b"\n"):
        line = raw.rstrip(b"\r").decode("utf-8", "replace")
        m = FRAME.match(line)
        if not m:
            continue
        seq, msg = int(m.group(2)), m.group(4)
        if seq in frames:
            if frames[seq] != msg:
                ev.I("seq %d seen with two different messages (capture corruption)" % seq)
            continue
        frames[seq] = msg
    seqs = sorted(frames)
    if seqs:
        missing = (seqs[-1] - seqs[0] + 1) - len(seqs)
        if missing:
            gaps, prev = [], seqs[0]
            for s in seqs[1:]:
                if s != prev + 1:
                    gaps.append("%d-%d" % (prev + 1, s - 1))
                prev = s
            ev.N("kmsg seq gaps (%d frames missing): %s%s" % (missing, ", ".join(gaps[:20]),
                                                               " ..." if len(gaps) > 20 else ""))
    return [(s, frames[s]) for s in seqs]


def evaluate(data, runner=None, runner_version=None, static=None):
    ev = Eval()
    frames = read_frames(data, ev)
    res = {"frames": len(frames)}

    # ---- survey records (section 5) --------------------------------------
    tgt = []            # (seq, kind, match)
    p1, p2 = {}, {}     # s -> (seq, match)
    summ, cand, chg, done = [], {}, [], []
    last_mmpd = None
    for seq, msg in frames:
        if not msg.startswith(PFX):
            continue
        last_mmpd = seq
        if len(msg.encode()) > LINE_MAX:
            ev.F("seq %d: mmpd-survey line is %d bytes (> %d)" % (seq, len(msg.encode()), LINE_MAX))
            continue
        for kind, rx in (("ok", R_OK), ("rejected", R_REJ), ("retry", R_RETRY), ("final", R_FINAL)):
            m = rx.match(msg)
            if m:
                tgt.append((seq, kind, m))
                break
        else:
            m = R_P1.match(msg) or R_P2.match(msg)
            if m:
                part = p1 if "part=1/2" in msg else p2
                s = int(m.group(1))
                if s in part:
                    ev.F("seq %d: second record for s=%d %s (first at seq %d)"
                         % (seq, s, "part=1/2" if part is p1 else "part=2/2", part[s][0]))
                else:
                    part[s] = (seq, m)
                continue
            m = R_SUM.match(msg)
            if m:
                summ.append((seq, m))
                continue
            m = R_CAND.match(msg)
            if m:
                if m.group(1) in cand:
                    ev.F("seq %d: second candidate %s record" % (seq, m.group(1)))
                else:
                    cand[m.group(1)] = (seq, m)
                continue
            m = R_CHG.match(msg)
            if m:
                chg.append((seq, m))
                continue
            m = R_DONE.match(msg)
            if m:
                done.append((seq, m))
                continue
            ev.F("seq %d: mmpd-survey record outside section 5: %s" % (seq, msg[:160]))

    # target (5.1 / item 1)
    kinds = [k for _, k, _ in tgt]
    ok = [x for x in tgt if x[1] == "ok"]
    first_phase = None
    for seq, k, m in tgt:
        if k == "rejected":
            ev.F("seq %d: pmu-target rejected reason=%s" % (seq, m.group(1)))
        if k == "final":
            ev.F("seq %d: pmu-regmap error=%s final" % (seq, m.group(1)))
    if kinds in (["ok"], ["retry", "ok"]):
        seq, _, m = ok[0]
        want_phase = "subsys" if kinds == ["ok"] else "late_init"
        if m.group(7) != want_phase:
            ev.F("pmu-target ok phase=%s, expected %s" % (m.group(7), want_phase))
        if (m.group(2), m.group(3)) != ("0x14060000", "0x10000"):
            ev.F("pmu-target ok res=%s+%s" % (m.group(2), m.group(3)))
        if m.group(4, 5, 6) != ("no", "no", "no"):
            ev.F("pmu-target ok clocks=%s resets=%s hwlocks=%s" % m.group(4, 5, 6))
        first_phase = m.group(7)
        res["target"] = {"seq": seq, "node": m.group(1), "phase": first_phase,
                         "retry_error": tgt[0][2].group(1) if kinds[0] == "retry" else None}
    elif kinds in (["rejected"], ["retry", "final"], ["retry", "rejected"]):
        pass                                    # FAIL recorded above
    elif kinds in ([], ["retry"]):
        ev.I("no pmu-target ok record (%s)" % ("none of the target records" if not kinds
                                               else "retry=late_init but no late record"))
    else:
        ev.F("target records not one section 3.1 outcome: %s" % kinds)

    if summ:
        sp = summ[0][1].group(2)
        if first_phase and sp != first_phase:
            ev.F("summary first_phase=%s but target phase=%s" % (sp, first_phase))
        first_phase = first_phase or sp
        if len(summ) > 1:
            ev.F("%d summary records" % len(summ))
    if not first_phase and 0 in p1:
        first_phase = p1[0][1].group(3)
    res["first_phase"] = first_phase

    # samples (5.2 / item 2)
    base = {"subsys": 2, "late_init": 1}.get(first_phase)
    obs = {}            # s -> dict
    partial = []
    for s in sorted(set(p1) | set(p2)):
        if s not in p1 or s not in p2:
            partial.append("s=%d missing %s" % (s, "part=1/2" if s not in p1 else "part=2/2"))
    allsamples = {}
    for s in sorted(p1):
        seq1, m = p1[s]
        t_ms, phase, pidx, dpu = int(m.group(2)), m.group(3), m.group(4), m.group(5)
        if base is not None:
            if s < base:
                wp = first_phase if s == 0 else "late_init"
                if phase != wp or pidx != "-":
                    ev.F("s=%d phase=%s pidx=%s, expected phase=%s pidx=-" % (s, phase, pidx, wp))
            elif phase != "periodic" or pidx != str(s - base):
                ev.F("s=%d phase=%s pidx=%s, expected periodic pidx=%d" % (s, phase, pidx, s - base))
            if s >= base + PERIODIC:
                ev.F("s=%d beyond the %d periodic samples" % (s, PERIODIC))
        ents = m.group(7).split(" ")
        names, vs, mis, err = [], [], [], False
        for e in ents:
            r = R_RAW.match(e)
            if not r:
                names = None
                break
            names.append(r.group(1))
            v, x, er = verdict_of(r.group(2), r.group(3))
            vs.append(v)
            mis.append(x)
            err |= er
        if names != NAMES:
            ev.F("s=%d part=1/2: raw entries are not the 16 domains in table order" % s)
            continue
        if err:
            ev.F("s=%d: ERR read: %s" % (s, " ".join(e for e in ents if "ERR" in e)))
        if dpu != vs[DPU]:
            ev.F("s=%d: dpu=%s but DPU raw gives %s" % (s, dpu, vs[DPU]))
        allsamples[s] = {"s": s, "seq1": seq1, "t_ms": t_ms, "phase": phase, "pidx": pidx,
                         "decon_drv": m.group(6), "verdict": vs, "mismatch": mis, "err": err}
    for s in sorted(p2):
        seq2, m = p2[s]
        items = m.group(2).split(" ")[1:]
        kn, kv, km = [], [], []
        for it in items:
            n, v = it.split("=")
            kn.append(n)
            kv.append(v.rstrip("!"))
            km.append(v.endswith("!"))
        if kn != NAMES:
            ev.F("s=%d part=2/2: verdicts are not the 16 domains in table order" % s)
            allsamples.pop(s, None)
            continue
        if s in allsamples:
            a = allsamples[s]
            if seq2 < a["seq1"]:
                ev.F("s=%d: part=2/2 (seq %d) before part=1/2 (seq %d)" % (s, seq2, a["seq1"]))
            for i, n in enumerate(NAMES):
                if kv[i] != a["verdict"][i] or km[i] != a["mismatch"][i]:
                    ev.F("s=%d %s: kernel verdict %s%s but raw gives %s%s" %
                         (s, n, kv[i], "!" * km[i], a["verdict"][i], "!" * a["mismatch"][i]))
            a["seq2"] = seq2
            obs[s] = a
    prev = None
    for s in sorted(obs):
        if prev is not None and (obs[s]["t_ms"] < obs[prev]["t_ms"] or obs[s]["seq1"] < obs[prev]["seq2"]):
            ev.F("s=%d is earlier (t_ms or seq) than s=%d" % (s, prev))
        prev = s
    if partial:
        ev.N("samples with one part missing: %s" % "; ".join(partial))
    res["observed_samples"] = sorted(obs)
    res["partial_samples"] = partial

    periodic_obs = [s for s in obs if obs[s]["phase"] == "periodic"]
    if base is None:
        ev.I("first phase unknown: samples cannot be placed")
    else:
        if 0 not in obs:
            ev.I("s=0 not observed")
        if (base - 1) not in obs:
            ev.I("late_init sample (s=%d) not observed" % (base - 1))
        if len(periodic_obs) < 6:
            ev.I("only %d of %d periodic samples observed" % (len(periodic_obs), PERIODIC))
    res["periodic_observed"] = len(periodic_obs)

    # summary records (5.3)
    for c in CANDIDATES:
        if c not in cand:
            ev.I("candidate %s record missing" % c)
    if not summ:
        ev.I("summary record missing")
    kernel_changes = None
    if chg:
        parts = {}
        for seq, m in chg:
            i, p, t = int(m.group(1)), int(m.group(2)), int(m.group(3))
            if i in parts:
                ev.F("seq %d: second changes part=%d" % (seq, i))
            parts[i] = (seq, p, t, m.group(4))
        ps = {v[1] for v in parts.values()}
        ts = {v[2] for v in parts.values()}
        if len(ps) != 1 or len(ts) != 1:
            ev.F("changes records disagree on part count or total: p=%s total=%s" % (ps, ts))
        else:
            p, t = ps.pop(), ts.pop()
            if p != max(1, -(-t // 8)):
                ev.F("changes p=%d but total=%d needs %d" % (p, t, max(1, -(-t // 8))))
            if any(i < 1 or i > p for i in parts):
                ev.F("changes part index outside 1..%d" % p)
            missing = [i for i in range(1, p + 1) if i not in parts]
            if missing:
                ev.I("changes parts missing: %s of %d" % (missing, p))
            else:
                kernel_changes = []
                for i in range(1, p + 1):
                    body = parts[i][3]
                    if body == " none":
                        if t != 0 or p != 1:
                            ev.F("changes 'none' with total=%d" % t)
                        continue
                    ents = body.split(" ")[1:]
                    if len(ents) > 8 or (i < p and len(ents) != 8):
                        ev.F("changes part=%d has %d entries" % (i, len(ents)))
                    for e in ents:
                        r = R_CHG1.match(e)
                        if not r or r.group(1) not in NAMES or int(r.group(4)) != int(r.group(2)) + 1:
                            ev.F("changes entry malformed: %s" % e)
                            continue
                        kernel_changes.append((r.group(1), int(r.group(2)), r.group(3),
                                               int(r.group(4)), r.group(5), int(r.group(6))))
                if len(kernel_changes) != t:
                    ev.F("changes total=%d but %d entries" % (t, len(kernel_changes)))
    else:
        ev.I("changes records missing")
    if not done:
        ev.I("done record missing")
    else:
        if len(done) > 1:
            ev.F("%d done records" % len(done))
        dseq, dm = done[0]
        if int(dm.group(2)) != 0:
            ev.F("done errors=%s" % dm.group(2))
        if last_mmpd is not None and last_mmpd > dseq:
            ev.F("mmpd-survey record after done (seq %d)" % last_mmpd)
        res["kernel_done"] = {"reads": int(dm.group(1)), "errors": int(dm.group(2))}

    # ---- vehicle records (items 3-6) --------------------------------------
    def first(pred):
        return next((s for s, m in frames if pred(m)), None)

    held = first(lambda m: m.startswith(M_UFS_HELD))
    pid1 = first(lambda m: m.startswith(M_PID1))
    snaps = [s for s, m in frames if m.startswith(M_SNAP)]
    snap = max(snaps) if snaps else None
    for name, v in (("UFS held record", held), ("PID1 held record", pid1), ("snapshot-complete record", snap)):
        if v is None:
            ev.I("%s missing" % name)
    if snap is not None:
        hw = [s for s in periodic_obs if obs[s]["seq1"] > snap and obs[s]["seq2"] > snap]
        res["held_window_samples"] = hw
        if not hw:
            ev.I("no observed periodic sample after the snapshot-complete record (seq %d)" % snap)

    for s, m in frames:
        if m.startswith(M_PROBE) or m.startswith(M_START):
            ev.F("seq %d: %s" % (s, m[:100]))
        if FAULTS.search(m):
            ev.F("seq %d: fault frame: %s" % (s, m[:160]))
        if held is not None and s > held and not m.startswith(M_UFS_HELD) and UFS_PROGRESS.search(m):
            ev.F("seq %d: UFS probe progress after the held record: %s" % (s, m[:120]))

    timer = [(s, int(M_TIMER.match(m).group(1))) for s, m in frames if M_TIMER.match(m)]
    dl = [s for s, m in frames if m.startswith(M_DEADLINE)]
    if not timer:
        ev.I("independent timer event=2 record missing")
    elif not any(abs(e - DEADLINE_MS) <= DEADLINE_TOL_MS for _, e in timer):
        ev.I("independent timer event=2 elapsed_ms=%s, not ~%d" % ([e for _, e in timer], DEADLINE_MS))
    if not dl:
        ev.I("deadline-reached record missing")
    end = min([s for s, _ in timer] + dl) if (timer or dl) else None

    hb, ready_seen, hb_before = [], False, 0
    for s, m in frames:
        if not m.startswith(M_ALIVE):
            continue
        kv = dict(x.split("=", 1) for x in m[len(M_ALIVE):].split() if "=" in x)
        if end is None or s < end:
            hb_before += 1
        for k in ("probe_req", "probe_ok", "start_req", "container"):
            if k not in kv:
                ev.I("seq %d: heartbeat without %s" % (s, k))
            elif kv[k] != "0":
                ev.F("seq %d: heartbeat %s=%s" % (s, k, kv[k]))
        r = kv.get("ready")
        if r == "1":
            ready_seen = True
        elif ready_seen:
            ev.I("seq %d: heartbeat ready=%s after ready=1" % (s, r))
        hb.append(s)
    if not hb_before:
        ev.I("no heartbeat before the deadline records")
    elif not ready_seen:
        ev.I("no heartbeat with ready=1")
    res["heartbeats"] = len(hb)

    # items 7 and 9 (outside the capture)
    res["runner"] = {"status": runner, "version": runner_version}
    if runner is None:
        ev.I("runner status not given")
    elif runner != "success":
        ev.I("runner reported no success (vehicle check)")
    if static is None:
        ev.I("static checks (forbidden-call grep, section 6) not given")
    elif static != "pass":
        ev.F("static checks failed")

    # ---- host-computed results -------------------------------------------
    order = sorted(obs)
    hc = {}
    for c in CANDIDATES:
        i = NAMES.index(c)
        vs = [obs[s]["verdict"][i] for s in order]
        hc[c] = {"verdicts": {v: vs.count(v) for v in ("on", "off", "ind")},
                 "stable": "yes" if vs and len(set(vs)) == 1 else "no",
                 "cfgmismatch_samples": sum(obs[s]["mismatch"][i] for s in order)}
    res["candidates"] = hc
    host_changes = []
    for a, b in zip(order, order[1:]):
        for i, n in enumerate(NAMES):
            if obs[a]["verdict"][i] != obs[b]["verdict"][i]:
                host_changes.append((n, a, obs[a]["verdict"][i], b, obs[b]["verdict"][i], obs[b]["t_ms"]))
    res["changes"] = host_changes
    res["table"] = {n: [obs[s]["verdict"][i] + "!" * obs[s]["mismatch"][i] for s in order]
                    for i, n in enumerate(NAMES)}

    # cross-check with the kernel's own summary (reported, does not change the result)
    xc = []
    nlogged = int(summ[0][1].group(1)) if summ else None
    complete = nlogged is not None and order == list(range(nlogged))
    if summ:
        want = {"subsys": 10, "late_init": 9}.get(first_phase)
        if want is not None and nlogged != want:
            xc.append("summary samples_logged=%d, expected %d" % (nlogged, want))
        if int(summ[0][1].group(3)) != PERIODIC:
            xc.append("summary periodic=%s, expected %d" % (summ[0][1].group(3), PERIODIC))
        if "kernel_done" in res and res["kernel_done"]["reads"] != 32 * nlogged:
            xc.append("done reads=%d, expected 32 x %d" % (res["kernel_done"]["reads"], nlogged))
    for c in CANDIDATES:
        if c not in cand:
            continue
        m = cand[c][1]
        k = {"verdicts": {"on": int(m.group(2)), "off": int(m.group(3)), "ind": int(m.group(4))},
             "stable": m.group(5), "cfgmismatch_samples": int(m.group(6))}
        if k["stable"] != hc[c]["stable"]:
            xc.append("%s: kernel stable=%s, host stable=%s" % (c, k["stable"], hc[c]["stable"]))
        if complete and k != hc[c]:
            xc.append("%s: kernel %s != host %s" % (c, k, hc[c]))
    if kernel_changes is not None and complete and sorted(kernel_changes) != sorted(host_changes):
        xc.append("changes: kernel %d entries != host %d entries" % (len(kernel_changes), len(host_changes)))
    if not complete:
        ev.N("kernel/host cross-check of counts and changes limited: observed samples %s, logged %s"
             % (order, nlogged))
    res["crosscheck_mismatches"] = xc

    result = "FAIL" if ev.fail else "INCONCLUSIVE" if ev.inc else "PASS"
    res.update(result=result, fail=ev.fail, inconclusive=ev.inc, notes=ev.notes)
    return res


def report(res, out=sys.stdout):
    p = lambda *a: print(*a, file=out)
    p("frames: %d; first_phase: %s; observed samples: %s; periodic observed: %d of %d"
      % (res["frames"], res["first_phase"], res["observed_samples"], res["periodic_observed"], PERIODIC))
    if res.get("held_window_samples") is not None:
        p("held-window samples (after snapshot-complete): %s" % res["held_window_samples"])
    p("runner: %s (version %s)" % (res["runner"]["status"], res["runner"]["version"]))
    p("verdicts per observed sample (! = cfgmismatch):")
    for n, vs in res["table"].items():
        p("  %-6s %s" % (n, " ".join("%-4s" % v for v in vs)))
    for c, h in res["candidates"].items():
        p("candidate %s verdicts=on:%d,off:%d,ind:%d stable=%s cfgmismatch_samples=%d"
          % (c, h["verdicts"]["on"], h["verdicts"]["off"], h["verdicts"]["ind"], h["stable"],
             h["cfgmismatch_samples"]))
    p("changes between observed samples: %d" % len(res["changes"]))
    for n, a, va, b, vb, t in res["changes"]:
        p("  %s: s%d=%s -> s%d=%s @%d ms" % (n, a, va, b, vb, t))
    for x in res["crosscheck_mismatches"]:
        p("CROSS-CHECK MISMATCH: %s" % x)
    for x in res["notes"]:
        p("note: %s" % x)
    for x in res["inconclusive"]:
        p("INCONCLUSIVE: %s" % x)
    for x in res["fail"]:
        p("FAIL: %s" % x)
    p("mm0a-eval: RESULT=%s" % res["result"])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("capture")
    ap.add_argument("--runner", choices=("success", "fail"))
    ap.add_argument("--runner-version")
    ap.add_argument("--static", choices=("pass", "fail"))
    ap.add_argument("--json")
    a = ap.parse_args()
    res = evaluate(open(a.capture, "rb").read(), a.runner, a.runner_version, a.static)
    report(res)
    if a.json:
        with open(a.json, "w") as f:
            json.dump(res, f, indent=1)
    return {"PASS": 0, "FAIL": 1}.get(res["result"], 2)


if __name__ == "__main__":
    sys.exit(main())
