#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""MM0a host evaluation of serial-ready.bin (mm0a brief section 8, fix round 1).

Usage:
  mm0a-eval.py serial-ready.bin --runner success|fail --runner-version V
               --static pass|fail --capture-log capture.log [--json OUT]

Only sequenced kmsg frames count: lines matching ^<prio>,<seq>,<us>,[^;]*; then the
message, deduplicated by seq. Console copies and L; logcat copies never count as
presence; they are only scanned for probe/start/fault text (which is a FAIL wherever
it appears). Prints the host-computed results and a last line
"mm0a-eval: RESULT=<PASS|INCONCLUSIVE|FAIL>"; exit status 0/2/1.

--runner/--runner-version (item 7) and --static (item 9: forbidden-call grep and the
section 6 DT checks) are outside the capture. Missing means not established.

Documentation/crownlte/mm0a-survey.md section 4 and "Fix round 1" give the rules.
"""
import argparse, json, re, sys

NAMES = ["AUD", "DCF", "DCPOST", "DCRD", "DPU", "DSPM", "DSPS", "G2D", "G3D",
         "ISPPRE", "ISPHQ", "ISPLP", "IVA", "MFC", "VTS", "CHUB"]
DPU = NAMES.index("DPU")
CANDIDATES = ("G2D", "MFC")
PMU_NODE = "/soc@0/system-controller@14060000"
PERIODIC = 8
FIRST_MS, PERIOD_MS = 15000, 15000
# phase -> (samples, reads, max changes, max change parts)
TOTALS = {"subsys": (10, 320, 144, 18), "late_init": (9, 288, 128, 16)}
LINE_MAX = 900
EARLY_TOL_MS = 20           # a periodic sample may not be earlier than its due time
LATE_TOL_MS = 2000          # ... and counts as timed only within this lateness
SURVEY_TS_TOL_MS = 2000     # survey t_ms (boottime) vs its frame timestamp
TS_BACKSTEP_US = 50000      # kmsg timestamps may step back this much across CPUs
DEADLINE_MS = 420000
DEADLINE_TOL_MS = 5000
CLOCK_TOL_MS = 5000         # PID1 elapsed_ms vs kmsg timestamp since the PID1 frame
HB_PERIOD_MS, HB_TOL_MS = 15000, 5000

MAX_SEQ = 10 ** 7           # far above any real boot; larger is a malformed frame


def rx(pattern):
    """All patterns ASCII-only: \\d is [0-9], never a Unicode digit int() would take."""
    return re.compile(pattern, re.A)


# kmsg header: prio,seq,usec,flag[,fields];  flag is '-', 'c' or '+' (r7: '-' and 'c')
# canonical decimal (no leading zeros: kmsg never prints them; R4 S18), bounded widths
FRAME = rx(r"^(0|[1-9][0-9]{0,2}),(0|[1-9][0-9]{0,7}),(0|[1-9][0-9]{0,14}),([-c+](?:,[!-:<-~]{1,64})?);(.*)$")
MAX_LINE = 4096             # a frame line is at most this long (kmsg records are ~1 KiB); R4 S19
FRAMEISH = rx(r"^[0-9]+,[0-9]+,")
# a frame copy carrying another line's start: an embedded frame header, a logcat or
# container line start, or a kmsg dictionary key
# bounded quantifiers: linear in the line length (R4 S19)
SPLICE = rx(r"[0-9]{1,3},[0-9]{1,8},[0-9]{1,15},[^;]{0,64};|[LP];[!-~]|\b(?:SUBSYSTEM|DEVICE)=")
# /dev/kmsg escapes every byte outside 0x20..0x7e, so a genuine frame body is printable ASCII
PRINTABLE = rx(r"^[\x20-\x7e]*$")
LOGCAT_KERNEL = rx(r"^L;\S+ \S+\s+0\s+0 \S (.*)$")
CRITICAL = ("mmpd-survey:", "crownlte-diag:", "exynos9810-ufs 11120000.ufs", "scsi host")
PFX = "mmpd-survey:"
REG = r"(?:[0-9a-f]{8}|ERR-?\d{1,4})"
R_OK = rx(r"^mmpd-survey: pmu-target ok node=(\S+) res=(0x[0-9a-f]+)\+(0x[0-9a-f]+) "
                  r"compat=exynos9810-pmu clocks=(no|yes) resets=(no|yes) hwlocks=(no|yes) "
                  r"via=device_node_to_regmap phase=(subsys|late_init)$")
R_REJ = rx(r"^mmpd-survey: pmu-target rejected reason=(compat|res|clocks|resets|hwlocks|phandle) "
                   r"phase=(subsys|late_init)$")
R_RETRY = rx(r"^mmpd-survey: pmu-regmap error=(-\d{1,4}) phase=subsys retry=late_init$")
R_FINAL = rx(r"^mmpd-survey: pmu-regmap error=(-\d{1,4}) phase=late_init final$")
R_P1 = rx(r"^mmpd-survey: s=(\d) part=1/2 t_ms=(\d{1,9}) phase=(subsys|late_init|periodic) "
                  r"pidx=([0-7]|-) dpu=(on|off|ind) decon_drv=(present|absent|nodev) raw=(.*)$")
R_RAW = rx(r"^([A-Z0-9]+):(%s)/(%s)$" % (REG, REG))
R_P2 = rx(r"^mmpd-survey: s=(\d) part=2/2 verdict((?: [A-Z0-9]+=(?:on|off|ind)!?){16})$")
R_SUM = rx(r"^mmpd-survey: summary samples_logged=(\d{1,2}) first_phase=(subsys|late_init) "
                   r"periodic=(\d{1,2})$")
R_CAND = rx(r"^mmpd-survey: candidate (G2D|MFC) verdicts=on:(\d{1,2}),off:(\d{1,2}),ind:(\d{1,2}) "
                    r"stable=(yes|no) cfgmismatch_samples=(\d{1,2})$")
R_CHG = rx(r"^mmpd-survey: changes part=(\d{1,2})/(\d{1,2}) total=(\d{1,3})( none|(?: \S+){1,8})$")
R_CHG1 = rx(r"^([A-Z0-9]+):s(\d)=(on|off|ind)->s(\d)=(on|off|ind)@(\d{1,9})$")
R_DONE = rx(r"^mmpd-survey: done reads=(\d{1,3}) errors=(\d{1,3})$")

M_UFS_HELD = "exynos9810-ufs 11120000.ufs: diagnostic first probe held for USB host"
M_PID1 = "crownlte-diag: ROMRAM PID1 running; UFS first probe held for host handshake"
M_SNAP = "crownlte-diag: UFS readiness snapshot complete; probe remains held"
# the exact texts (int16-sleepu-r7, build-60); a frame with the prefix and any other text is malformed
EXACT = {
    M_UFS_HELD: M_UFS_HELD,
    M_PID1: M_PID1 + "; PID1 never opens block devices",
    M_SNAP: M_SNAP,
}
M_PROBE = "crownlte-diag: UFS probe frame accepted"
M_START = "crownlte-diag: ROMRAM start frame accepted"
M_ALIVE = "crownlte-diag: alive "
M_TIMER_PFX = "crownlte-diag: independent timer event=2 "
M_TIMER_ANY_PFX = "crownlte-diag: independent timer event="
M_TIMER_ANY = rx(r"^crownlte-diag: independent timer event=([0-9]{1,3}) reason=([0-9]{1,3}) errno=([0-9]{1,6}) "
                 r"elapsed_ms=([0-9]{1,9}) clock_sample_valid=([0-9]{1,3})$")
# build-60 records that mean the restart path did not go as planned (init.c); any of them makes
# the run INCONCLUSIVE whatever the runner says (R4 S17)
RESTART_ANOMALY = ("crownlte-diag: independent restart syscall returned",
                   "crownlte-diag: independent timer restart returned",
                   "crownlte-diag: early restart returned",
                   "crownlte-diag: independent timer child reaped",
                   "crownlte-diag: independent timer creation failed",
                   "crownlte-diag: independent timer child cannot be waited",
                   "crownlte-diag: independent timer waitpid failed",
                   "crownlte-diag: host DONE frame accepted",
                   "crownlte-diag: UFS/ROM stage disabled",
                   "crownlte-diag: UFS host ready while the stage is disabled")
HB_DRIFT_MS = 2000          # heartbeat k carries elapsed_ms in [15000 k, 15000 k + 2000] (r7: <= 601)
HB_INITIAL_MS = 1000        # heartbeat 0: ready=0, elapsed_ms <= 1000, the frame right after the snapshot
M_TIMER = rx(r"^crownlte-diag: independent timer event=2 reason=1 errno=([0-9]{1,6}) elapsed_ms=([0-9]{1,9}) "
             r"clock_sample_valid=([0-9]{1,3})$")
M_DEADLINE = "crownlte-diag: diagnostic deadline reached; independent child requesting default restart"
EXACT[M_DEADLINE] = M_DEADLINE + "; physical fallback may be required"
# every build-60 heartbeat field, in order (all 35 of int16-sleepu-r7 match)
HB_STRICT = rx(r"^crownlte-diag: alive elapsed_ms=([0-9]{1,9}) deadline_s=420 USB (stage=[!-~]{1,40} "
               r"errno=[0-9]{1,6} udc=[!-~]{1,40}) ready=([01]) probe_req=([0-9]{1,6}) probe_ok=([0-9]{1,6}) "
               r"start_req=([0-9]{1,6}) container=([0-9]{1,9}) reaped=[0-9]{1,9} killed=[0-9]{1,9} "
               r"cache=[0-9]{1,12} sent=[0-9]{1,12} cache_dropped=([0-9]{1,12}) kmsg_lost=([0-9]{1,12}) "
               r"(kernel=[!-~]{1,80} ufs_stage=[!-~]{1,40} ufs_errno=-?[0-9]{1,6} sleep_ok=[01])$")
FAULTS = rx(r"Unhandled fault|\bSError|Internal error|\bWARNING:|\bBUG:")
UFS_PROGRESS = rx(r"scsi host\d+: ufshcd|UFS probe bind|ufshcd|11120000\.ufs")
# UFS probe progress in text that cannot be placed against the held record (unsequenced lines,
# conflicting copies): device-prefixed UFS messages, not kmsg dictionary lines
UFS_PROGRESS_TEXT = rx(r"scsi host\d+: ufshcd|UFS probe bind|ufshcd|11120000\.ufs: ")
HB_VAL = rx(r"^[0-9]{1,12}$")
HB_KEYS = ("elapsed_ms", "ready", "probe_req", "probe_ok", "start_req", "container",
           "cache_dropped", "kmsg_lost")
HB_ZERO = ("probe_req", "probe_ok", "start_req", "container")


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


def ranges(seqs):
    out, seqs = [], sorted(seqs)
    for s in seqs:
        if out and s == out[-1][1] + 1:
            out[-1][1] = s
        else:
            out.append([s, s])
    return ["%d" % a if a == b else "%d-%d" % (a, b) for a, b in out]


class Eval:
    def __init__(self):
        self.fail, self.inc, self.notes = [], [], []

    def F(self, m):
        self.fail.append(m)

    def I(self, m):
        self.inc.append(m)

    def N(self, m):
        self.notes.append(m)


def hazard(text):
    """Probe/start/fault/UFS-progress evidence in text that may not be placeable."""
    if M_PROBE in text or M_START in text:
        return "probe/start"
    if FAULTS.search(text):
        return "fault"
    if UFS_PROGRESS_TEXT.search(text) and M_UFS_HELD not in text:
        return "UFS probe progress"
    return None


def read_frames(data, ev):
    """Sequenced frames {seq: (ts_us, msg)} and the seqs whose content is lost.

    S9: a seq is kept only if its content is settled: one distinct copy that is not
    spliced, or one clean copy with every other copy a splice of the same identity
    (prio, timestamp, flag and any header fields; fix round 3) whose text before the
    splice point is a prefix of the clean copy.
    Anything else (a spliced single copy, two different clean copies, different
    identity) is lost, whatever the prefix. Every copy is scanned for hazards."""
    variants = {}
    # S23: a nonempty tail without its newline is a partial record: the capture ended inside a line.
    # It is never parsed as a frame (still scanned for hazards), and the run is not complete.
    nl = data.rfind(b"\n")
    tail = data[nl + 1:]
    if tail:
        text = tail.decode("utf-8", "replace")
        ev.I("unterminated tail of %d bytes (the capture ends inside a line): %r" % (len(tail), text[:80]))
        if hazard(text):
            ev.F("%s text in the unterminated tail: %s" % (hazard(text), text[:120]))
        data = data[:nl + 1]
    for raw in data.split(b"\n"):
        line = raw.rstrip(b"\r").decode("utf-8", "replace")
        m = FRAME.match(line) if len(line) <= MAX_LINE else None
        if not m:
            if len(line) > MAX_LINE and FRAMEISH.match(line[:40]):
                ev.I("frame line of %d bytes (> %d): malformed" % (len(line), MAX_LINE))
            if FRAMEISH.match(line):
                ev.I("malformed frame header (out-of-range field): %s" % line[:60])
            # console copies, L; logcat copies and splice fragments: hazard scan only
            lc = LOGCAT_KERNEL.match(line)
            text = lc.group(1) if lc else (None if line.startswith("L;") else line)
            if text and hazard(text):
                ev.F("%s text in an unsequenced line: %s" % (hazard(text), text[:120]))
            continue
        seq = int(m.group(2))
        # copy identity (R3 P1): every header field as spelled (R4 S18), the flag included, then the text
        v = (m.group(1), m.group(3), m.group(4), m.group(5))
        if seq > MAX_SEQ:
            ev.I("frame seq %d beyond %d: malformed" % (seq, MAX_SEQ))
            continue
        vs = variants.setdefault(seq, [])
        if v not in vs:
            vs.append(v)
    frames, lost = {}, set()
    for seq, vs in variants.items():
        for *_, txt in vs:
            h = hazard(txt)
            if h:
                ev.F("seq %d: %s frame%s: %s" % (seq, h, " (one of %d conflicting copies)" % len(vs)
                                                  if len(vs) > 1 else "", txt[:140]))
        # a survey/vehicle record is a complete line: kmsg flag "-" and no extra header fields
        # (all 126 of int16-sleepu-r7 are); any other header makes that copy unclean
        clean = [v for v in vs if not SPLICE.search(v[3]) and PRINTABLE.match(v[3])
                 and (v[2] == "-" or not v[3].startswith(CRITICAL))]
        keep = None
        if len(clean) == 1:
            c = clean[0]
            def cut(t):     # the text before the first splice marker or corrupt byte
                m1, m2 = SPLICE.search(t), re.search(r"[^\x20-\x7e]", t)
                return t[:min(x.start() for x in (m1, m2) if x)] if (m1 or m2) else None
            if all(v[:3] == c[:3] and cut(v[3]) is not None and c[3].startswith(cut(v[3]))
                   for v in vs if v != c):
                keep = c
        if keep is not None:
            frames[seq] = (int(keep[1]), keep[3])
            if len(vs) > 1:
                ev.N("seq %d: %d copies; the clean one is consistent with the spliced ones; kept" % (seq, len(vs)))
        else:
            lost.add(seq)
            ev.N("seq %d: content unresolved (%d copies, %d clean); counted as lost" % (seq, len(vs), len(clean)))
    return frames, lost


def intervals(present, top):
    """Missing seq intervals in 0..top given the sorted present seqs (no per-seq set)."""
    out, nxt = [], 0
    for q in present:
        if q > nxt:
            out.append((nxt, q - 1))
        nxt = q + 1
    if top >= nxt:
        out.append((nxt, top))
    return out


def fmt_iv(ivs, limit=20):
    t = ["%d" % a if a == b else "%d-%d" % (a, b) for a, b in ivs[:limit]]
    return ", ".join(t) + (" ..." if len(ivs) > limit else "")


CL_OPEN = rx(r"^open (COM[0-9]{1,3}) at ([0-9]{1,6}\.[0-9])s \(bytes so far ([0-9]{1,12})\)$")
CL_DROP = rx(r"^drop at ([0-9]{1,6}\.[0-9])s after ([0-9]{1,12}) bytes on this open \(total ([0-9]{1,12})\): (.*)$")
CL_DONE = rx(r"^done bytes=([0-9]{1,12})$")
# explicit send records of the capture script ("READY sent at 33.3s", "PROBE + ROMRAM-START sent at 26.9s")
CL_SEND = rx(r"^([A-Z][A-Z0-9-]{0,40}(?: \+ [A-Z][A-Z0-9-]{0,40}){0,4}) sent at [0-9]{1,6}\.[0-9]s$")


def capture_boundary(log, size, ev):
    """R4 S17: the capture is complete through its tail only if the READY-only capture script's
    own log (ready-capture.ps1) shows one open from 0 bytes, READY sent, no PROBE/START, exactly
    one drop whose running total equals the file, the port gone after it, no reopen, and a last
    line `done bytes=` equal to the file. That is: the stream ended because the phone went away,
    and the file holds every byte received."""
    if log is None:
        ev.I("capture log not given: the end of the capture is not established")
        return
    lines = [l.rstrip("\r") for l in log.splitlines() if l.strip()]
    # S24: PROBE/START only from an explicit send record, not from any diagnostic text
    sends = [(i, CL_SEND.match(l).group(1).split(" + ")) for i, l in enumerate(lines) if CL_SEND.match(l)]
    if any("PROBE" in t or "START" in t for _, ts in sends for t in ts):
        ev.F("capture log: the capture script sent PROBE/START (not READY-only)")
    opens = [(i, CL_OPEN.match(l)) for i, l in enumerate(lines) if CL_OPEN.match(l)]
    drops = [(i, CL_DROP.match(l)) for i, l in enumerate(lines) if CL_DROP.match(l)]
    dones = [(i, CL_DONE.match(l)) for i, l in enumerate(lines) if CL_DONE.match(l)]
    ok = True
    if len(opens) != 1 or opens[0][1].group(3) != "0":
        ev.I("capture log: %d port opens (expected exactly one, from 0 bytes)" % len(opens))
        ok = False

    if len(drops) != 1 or (opens and drops[0][0] < opens[0][0]):
        ev.I("capture log: %d drops (expected exactly one, after the open: the phone restarting)" % len(drops))
        ok = False
    if len(dones) != 1 or dones[0][0] != len(lines) - 1:
        ev.I("capture log: `done bytes=` is not the single last line")
        ok = False
    if not ok:
        return
    di, dm = drops[0]
    oi, om = opens[0]
    # S24: READY between the successful open and the drop
    if not any(oi < i < di and ts == ["READY"] for i, ts in sends):
        ev.I("capture log: no READY sent between the open and the drop")
    total, done = int(dm.group(3)), int(dones[0][1].group(1))
    if not total == done == size:
        ev.I("capture log: total at the drop %d, done %d, file %d bytes: the file is not the whole stream"
             % (total, done, size))
    if int(dm.group(2)) != total:
        ev.I("capture log: bytes on the only open (%s) differ from the total (%d)" % (dm.group(2), total))
    # S24: the port that was opened is the one that went away
    gone = "The port '%s' does not exist" % om.group(1)
    if not any(gone in l for l in lines[di + 1:]):
        ev.I("capture log: no sign that %s went away after the drop" % om.group(1))


def evaluate(data, runner=None, runner_version=None, static=None, capture_log=None):
    ev = Eval()
    capture_boundary(capture_log, len(data), ev)
    frames, lost = read_frames(data, ev)
    seqs = sorted(frames)
    res = {"frames": len(frames)}
    # kmsg seq starts at 0 at boot and PID1 replays from there: every seq up to the last one
    # seen without a settled frame is lost (intervals, never a per-seq set)
    top = max(seqs + sorted(lost)) if (seqs or lost) else -1
    gap_iv = intervals(seqs, top)
    nmissing = sum(b - a + 1 for a, b in gap_iv)
    fl = [(s, frames[s][0], frames[s][1]) for s in seqs]

    # kmsg timestamps in seq order (S2)
    back = [(a[0], b[0]) for a, b in zip(fl, fl[1:]) if b[1] < a[1] - TS_BACKSTEP_US]
    if back:
        ev.I("kmsg timestamps go backwards (> %d ms) at seq %s" % (TS_BACKSTEP_US // 1000,
             ", ".join("%d->%d" % x for x in back[:10])))

    # ---- survey records (section 5) --------------------------------------
    rec = {}            # key -> (seq, match); keys: ok retry rejected final p1/s p2/s sum cand/X chg/i done
    order = []          # (seq, key) of every survey record
    for seq, t_us, msg in fl:
        if not msg.startswith(PFX):
            continue
        if len(msg.encode()) > LINE_MAX:
            ev.F("seq %d: mmpd-survey line is %d bytes (> %d)" % (seq, len(msg.encode()), LINE_MAX))
            continue
        key = m = None
        for k, rx in (("ok", R_OK), ("rejected", R_REJ), ("retry", R_RETRY), ("final", R_FINAL),
                      ("p1", R_P1), ("p2", R_P2), ("sum", R_SUM), ("cand", R_CAND), ("chg", R_CHG),
                      ("done", R_DONE)):
            m = rx.match(msg)
            if m:
                key = k
                break
        if key is None:
            ev.F("seq %d: mmpd-survey record outside section 5: %s" % (seq, msg[:160]))
            continue
        if key in ("p1", "p2"):
            key = "%s/%d" % (key, int(m.group(1)))
        elif key == "cand":
            key = "cand/" + m.group(1)
        elif key == "chg":
            key = "chg/%d" % int(m.group(1))
        if key in rec:
            ev.F("seq %d: second %s record (first at seq %d)" % (seq, key, rec[key][0]))
            continue
        rec[key] = (seq, m)
        order.append((seq, key))

    # target (5.1, item 1)
    kinds = [k for _, k in order if k in ("ok", "retry", "rejected", "final")]
    first_phase = None
    for k in ("rejected", "final"):
        if k in rec:
            ev.F("seq %d: %s" % (rec[k][0], rec[k][1].group(0)))
    if kinds in (["ok"], ["retry", "ok"]):
        seq, m = rec["ok"]
        want = "subsys" if kinds == ["ok"] else "late_init"
        if m.group(7) != want:
            ev.F("pmu-target ok phase=%s, expected %s" % (m.group(7), want))
        if m.group(1) != PMU_NODE:
            ev.F("pmu-target ok node=%s, expected %s" % (m.group(1), PMU_NODE))
        if (m.group(2), m.group(3)) != ("0x14060000", "0x10000"):
            ev.F("pmu-target ok res=%s+%s" % (m.group(2), m.group(3)))
        if m.group(4, 5, 6) != ("no", "no", "no"):
            ev.F("pmu-target ok clocks=%s resets=%s hwlocks=%s" % m.group(4, 5, 6))
        first_phase = want
        res["target"] = {"seq": seq, "phase": m.group(7),
                         "retry_error": rec["retry"][1].group(1) if "retry" in rec else None}
    elif kinds in (["rejected"], ["retry", "final"], ["retry", "rejected"]):
        pass
    elif kinds in ([], ["retry"]):
        ev.I("no pmu-target ok record (%s)" % ("none of the target records" if not kinds
                                               else "retry=late_init but no late record"))
        if kinds == ["retry"]:
            first_phase = "late_init"
    else:
        ev.F("target records not one section 3.1 outcome: %s" % kinds)
    if "sum" in rec:
        sp = rec["sum"][1].group(2)
        if first_phase and sp != first_phase:
            ev.F("summary first_phase=%s but the target records say %s" % (sp, first_phase))
        first_phase = first_phase or sp
    res["first_phase"] = first_phase
    tot = TOTALS.get(first_phase)
    nsamp = tot[0] if tot else 10
    base = {"subsys": 2, "late_init": 1}.get(first_phase)

    # samples (5.2, item 2), cadence (S3)
    obs, partial, allsamples = {}, [], {}
    for s in range(10):
        a, b = "p1/%d" % s, "p2/%d" % s
        if (a in rec) != (b in rec):
            partial.append("s=%d missing %s" % (s, "part=1/2" if a not in rec else "part=2/2"))
        if s >= nsamp and (a in rec or b in rec):
            ev.F("s=%d beyond the %d samples of the %s path" % (s, nsamp, first_phase))
    for s in range(nsamp):
        if "p1/%d" % s not in rec:
            continue
        seq1, m = rec["p1/%d" % s]
        t_ms, phase, pidx, dpu = int(m.group(2)), m.group(3), m.group(4), m.group(5)
        if base is not None:
            if s < base:
                wp = first_phase if s == 0 else "late_init"
                if phase != wp or pidx != "-":
                    ev.F("s=%d phase=%s pidx=%s, expected phase=%s pidx=-" % (s, phase, pidx, wp))
                    continue
            elif phase != "periodic" or pidx != str(s - base):
                ev.F("s=%d phase=%s pidx=%s, expected periodic pidx=%d" % (s, phase, pidx, s - base))
                continue
        elif phase == "periodic" and pidx == "-" or phase != "periodic" and pidx != "-":
            ev.F("s=%d phase=%s pidx=%s inconsistent" % (s, phase, pidx))
            continue
        ents = m.group(7).split(" ")
        names, vs, mis, err = [], [], [], False
        for e in ents[:17]:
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
        ts_ms = frames[seq1][0] // 1000
        if abs(t_ms - ts_ms) > SURVEY_TS_TOL_MS:
            ev.I("s=%d: t_ms=%d but its frame is stamped %d ms" % (s, t_ms, ts_ms))
        allsamples[s] = {"s": s, "seq1": seq1, "t_ms": t_ms, "phase": phase, "pidx": pidx,
                         "decon_drv": m.group(6), "verdict": vs, "mismatch": mis}
    for s in range(nsamp):
        if "p2/%d" % s not in rec:
            continue
        seq2, m = rec["p2/%d" % s]
        kn, kv, km = [], [], []
        for it in m.group(2).split(" ")[1:]:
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
            for i, n in enumerate(NAMES):
                if kv[i] != a["verdict"][i] or km[i] != a["mismatch"][i]:
                    ev.F("s=%d %s: kernel verdict %s%s but raw gives %s%s" %
                         (s, n, kv[i], "!" * km[i], a["verdict"][i], "!" * a["mismatch"][i]))
            a["seq2"] = seq2
            obs[s] = a
    if partial:
        ev.N("samples with one part missing: %s" % "; ".join(partial))
    prev = None
    for s in sorted(obs):
        if prev is not None and obs[s]["t_ms"] < obs[prev]["t_ms"]:
            ev.F("s=%d t_ms=%d is earlier than s=%d t_ms=%d" % (s, obs[s]["t_ms"], prev, obs[prev]["t_ms"]))
        prev = s
    res["observed_samples"] = sorted(obs)
    res["partial_samples"] = partial

    timed = []
    for s in sorted(obs):
        o = obs[s]
        if o["phase"] == "periodic" and o["pidx"] != "-":
            due = FIRST_MS + PERIOD_MS * int(o["pidx"])
            o["due"] = due
            if o["t_ms"] < due - EARLY_TOL_MS:
                ev.F("s=%d pidx=%s at t_ms=%d, before its due time %d" % (s, o["pidx"], o["t_ms"], due))
            elif o["t_ms"] > due + LATE_TOL_MS:
                ev.N("s=%d pidx=%s at t_ms=%d, %d ms after its due time: not a timed sample"
                     % (s, o["pidx"], o["t_ms"], o["t_ms"] - due))
            else:
                timed.append(s)
        elif o["t_ms"] >= FIRST_MS:
            ev.I("s=%d (%s) at t_ms=%d, not before the first periodic sample" % (s, o["phase"], o["t_ms"]))
    periodic_obs = [s for s in obs if obs[s]["phase"] == "periodic"]
    if base is None:
        ev.I("first phase unknown: samples cannot be placed")
    else:
        if 0 not in obs:
            ev.I("s=0 not observed")
        if (base - 1) not in obs:
            ev.I("late_init sample (s=%d) not observed" % (base - 1))
        if len(timed) < 6:
            ev.I("only %d of %d periodic samples observed within their time windows (%d observed)"
                 % (len(timed), PERIODIC, len(periodic_obs)))
    res["periodic_observed"] = len(periodic_obs)
    res["periodic_timed"] = len(timed)

    # summary records (5.3), completion totals (S3), bounded change parsing (S5)
    for c in CANDIDATES:
        if "cand/" + c not in rec:
            ev.I("candidate %s record missing" % c)
    if "sum" not in rec:
        ev.I("summary record missing")
    elif tot:
        m = rec["sum"][1]
        if (int(m.group(1)), int(m.group(3))) != (tot[0], PERIODIC):
            ev.F("summary samples_logged=%s periodic=%s; the %s path completes with %d and %d"
                 % (m.group(1), m.group(3), first_phase, tot[0], PERIODIC))
    if tot:
        for c in CANDIDATES:
            if "cand/" + c in rec:
                m = rec["cand/" + c][1]
                if sum(int(m.group(i)) for i in (2, 3, 4)) != tot[0] or int(m.group(6)) > tot[0]:
                    ev.F("candidate %s counts %s do not total %d samples" % (c, m.group(0)[13:], tot[0]))
    chg_keys = sorted(int(k[4:]) for k in rec if k.startswith("chg/"))
    kernel_changes, p = None, None
    if chg_keys:
        ps = {int(rec["chg/%d" % i][1].group(2)) for i in chg_keys}
        ts_ = {int(rec["chg/%d" % i][1].group(3)) for i in chg_keys}
        if len(ps) != 1 or len(ts_) != 1:
            ev.F("changes records disagree on part count or total: p=%s total=%s" % (sorted(ps), sorted(ts_)))
        else:
            p, t = ps.pop(), ts_.pop()
            maxc, maxp = (tot[2], tot[3]) if tot else (144, 18)
            if t > maxc or p != max(1, -(-t // 8)) or p > maxp or any(i < 1 or i > p for i in chg_keys):
                ev.F("changes part/total out of range: parts %s of %d, total %d (max %d in %d parts)"
                     % (chg_keys, p, t, maxc, maxp))
                p = None
            else:
                missing = [i for i in range(1, p + 1) if i not in chg_keys]
                if missing:
                    ev.I("changes parts missing: %s of %d" % (missing, p))
                else:
                    kernel_changes, seen = [], set()
                    for i in range(1, p + 1):
                        body = rec["chg/%d" % i][1].group(4)
                        if body == " none":
                            if t != 0 or p != 1:
                                ev.F("changes 'none' with total=%d" % t)
                            continue
                        ents = body.split(" ")[1:]
                        if i < p and len(ents) != 8:
                            ev.F("changes part=%d has %d entries" % (i, len(ents)))
                        for e in ents:
                            r = R_CHG1.match(e)
                            if (not r or r.group(1) not in NAMES or int(r.group(4)) != int(r.group(2)) + 1
                                    or int(r.group(4)) >= nsamp or r.group(3) == r.group(5)):
                                ev.F("changes entry malformed: %s" % e)
                                continue
                            if (r.group(1), r.group(2)) in seen:
                                ev.F("changes entry duplicated: %s" % e)
                                continue
                            seen.add((r.group(1), r.group(2)))
                            kernel_changes.append((r.group(1), int(r.group(2)), r.group(3),
                                                   int(r.group(4)), r.group(5), int(r.group(6))))
                    if len(kernel_changes) != t:
                        ev.F("changes total=%d but %d entries" % (t, len(kernel_changes)))
    else:
        ev.I("changes records missing")
    if "done" not in rec:
        ev.I("done record missing")
    else:
        m = rec["done"][1]
        if int(m.group(2)) != 0:
            ev.F("done errors=%s" % m.group(2))
        if tot and int(m.group(1)) != tot[1]:
            ev.F("done reads=%s; the %s path completes with %d" % (m.group(1), first_phase, tot[1]))
        res["kernel_done"] = {"reads": int(m.group(1)), "errors": int(m.group(2))}

    # every present survey record in the kernel's print order (S2/S3)
    expected = []
    if first_phase:
        expected = (["ok"] if first_phase == "subsys" else ["retry", "ok"])
        for s in range(nsamp):
            expected += ["p1/%d" % s, "p2/%d" % s]
        expected += ["sum", "cand/G2D", "cand/MFC"]
        expected += ["chg/%d" % i for i in range(1, (p or 1) + 1)]
        expected += ["done"]
        pres = [(rec[k][0], k) for k in expected if k in rec]
        if [x[0] for x in pres] != sorted(x[0] for x in pres):
            ev.F("survey records out of print order: %s" % [k for _, k in sorted(pres)][:24])

    # capture loss (S1, S8). Ruling (owner and Sol, R2): every unexplained gap, every lost
    # frame and every reported device-side loss is INCONCLUSIVE. A gap could be cleared only
    # with independent evidence that every missing seq was a survey record AND that the
    # transport deletes whole frames only; this capture path also splices frame contents,
    # so nothing is cleared. Every absent mandatory survey record is INCONCLUSIVE too, with
    # a diagnostic of the gap slots its order and time would allow (none = not explainable
    # by capture loss at all).
    if gap_iv:
        ev.I("unexplained capture loss, could conceal probe/start/fault evidence: seq %s (%d frames)"
             % (fmt_iv(gap_iv), nmissing))
    absent = [k for k in expected if k not in rec] if expected else []
    if absent:
        def window(k):
            """(lowest, highest) kmsg time in ms the record k could carry."""
            if k.startswith(("p1/", "p2/")):
                s_ = int(k[3:])
                if base is not None and s_ >= base:
                    due = FIRST_MS + PERIOD_MS * (s_ - base)
                    return due - EARLY_TOL_MS, due + LATE_TOL_MS
                return 0, FIRST_MS
            return None
        diag = []
        for k in absent:
            prv = [rec[x][0] for x in expected[:expected.index(k)] if x in rec]
            nxt = [rec[x][0] for x in expected[expected.index(k) + 1:] if x in rec]
            lo, hi = (prv[-1] if prv else -1), (nxt[0] if nxt else top + 1)
            w = window(k)
            slots = []
            for a, b in gap_iv:
                a, b = max(a, lo + 1), min(b, hi - 1)
                if a > b:
                    continue
                if w is not None:
                    before = [frames[q][0] // 1000 for q in seqs if q < a][-1:]
                    after = [frames[q][0] // 1000 for q in seqs if q > b][:1]
                    if (before and before[0] > w[1]) or (after and after[0] < w[0]):
                        continue
                slots.append((a, b))
            diag.append("%s (%s)" % (k, "fits seq " + fmt_iv(slots, 4) if slots else "no eligible slot"))
        ev.I("mandatory survey records absent: %s" % "; ".join(diag[:12]) + (" ..." if len(diag) > 12 else ""))
    res["gaps"] = ["%d" % a if a == b else "%d-%d" % (a, b) for a, b in gap_iv[:50]]

    # ---- vehicle records (items 3-6, S1, S2) -------------------------------
    def find(prefix):
        hits = []
        for s, _, m in fl:
            if m.startswith(prefix):
                if m == EXACT.get(prefix, m):
                    hits.append(s)
                else:
                    ev.I("seq %d: malformed vehicle record: %s" % (s, m[:120]))
        return hits

    held, pid1, snaps = find(M_UFS_HELD), find(M_PID1), find(M_SNAP)
    for name, v in (("UFS held record", held), ("PID1 held record", pid1), ("snapshot-complete record", snaps)):
        if not v:
            ev.I("%s missing" % name)
    held, pid1 = (held[0] if held else None), (pid1[0] if pid1 else None)
    snap = max(snaps) if snaps else None
    if None not in (held, pid1, snap) and not (held < pid1 < snap):
        ev.I("held -> PID1 -> snapshot records out of order (seq %d, %d, %d)" % (held, pid1, snap))
    if snap is not None:
        hw = [s for s in timed if obs[s]["seq1"] > snap and obs[s]["seq2"] > snap]
        res["held_window_samples"] = hw
        if not hw:
            ev.I("no timed periodic sample after the snapshot-complete record (seq %d)" % snap)
    if held is not None:
        for s, _, m in fl:
            if s > held and not m.startswith(M_UFS_HELD) and UFS_PROGRESS.search(m):
                ev.F("seq %d: UFS probe progress after the held record: %s" % (s, m[:120]))

    base_ms = frames[pid1][0] / 1000.0 if pid1 is not None else None
    # every PID1/survey prefix must start the text (an altered or shifted prefix hides a record)
    for s, _, m in fl:
        for pfx in ("crownlte-diag:", "mmpd-survey:"):
            if pfx in m and not m.startswith(pfx + " "):
                ev.I("seq %d: %s text not at the start of the record: %s" % (s, pfx, m[:100]))
        if m.startswith(RESTART_ANOMALY):
            ev.I("seq %d: restart-path record (the planned restart did not happen as designed): %s" % (s, m[:120]))
    # every deadline timer event, not only the first (R4 S17)
    events = {}
    for s, _, m in fl:
        if m.startswith(M_TIMER_ANY_PFX):
            tm_ = M_TIMER_ANY.match(m)
            if not tm_:
                ev.I("seq %d: malformed timer event record: %s" % (s, m[:100]))
                continue
            events.setdefault(int(tm_.group(1)), []).append((s, tm_))
    for e_, lst in sorted(events.items()):
        if e_ not in (1, 2):
            ev.I("unexpected timer event=%d at seq %s" % (e_, [x[0] for x in lst]))
        if len(lst) > 1:
            ev.I("timer event=%d recorded %d times (seq %s): contradictory or duplicate" % (e_, len(lst), [x[0] for x in lst]))
        for s, tm_ in lst:
            if tm_.group(2) != "1" or tm_.group(3) != "0" or tm_.group(5) != "1":
                ev.I("seq %d: timer event=%d reason=%s errno=%s clock_sample_valid=%s"
                     % (s, e_, tm_.group(2), tm_.group(3), tm_.group(5)))
    timers = [(s, M_TIMER.match(m)) for s, _, m in fl if M_TIMER.match(m)]
    dls = find(M_DEADLINE)
    if len(dls) > 1:
        ev.I("deadline-reached record %d times (seq %s)" % (len(dls), dls))
    tseq = None
    if not timers:
        ev.I("independent timer event=2 record missing")
    else:
        tseq, tm = timers[0]
        el = int(tm.group(2))
        if tm.group(1) != "0" or tm.group(3) != "1":
            ev.I("timer event=2 errno=%s clock_sample_valid=%s" % (tm.group(1), tm.group(3)))
        if abs(el - DEADLINE_MS) > DEADLINE_TOL_MS:
            ev.I("timer event=2 elapsed_ms=%d, not %d +- %d" % (el, DEADLINE_MS, DEADLINE_TOL_MS))
        if base_ms is not None:
            real = frames[tseq][0] / 1000.0 - base_ms
            if abs(real - el) > CLOCK_TOL_MS:
                ev.I("timer event=2 says elapsed_ms=%d but its frame is %.0f ms after the PID1 frame" % (el, real))
        last_survey = max([rec[k][0] for k in rec if k.startswith(("p1/", "p2/", "done"))] or [None]) \
            if rec else None
        if "done" not in rec or tseq < rec["done"][0] or (last_survey is not None and tseq < last_survey):
            ev.I("timer event=2 (seq %d) is not after the survey's done record" % tseq)
    if not dls:
        ev.I("deadline-reached record missing")
    elif tseq is not None and dls[0] < tseq:
        ev.I("restart request (seq %d) before the timer event=2 (seq %d)" % (dls[0], tseq))
    end = tseq if tseq is not None else (dls[0] if dls else None)

    hbs, ready_seq, ready_seen, consts, ready_after = [], None, False, {}, set()
    for s, t_us, m in fl:
        if not m.startswith(M_ALIVE):
            continue
        toks = m[len(M_ALIVE):].split()
        kv, dup = {}, set()
        for x in toks:
            if "=" in x:
                k, v = x.split("=", 1)
                if k in kv:
                    dup.add(k)
                kv.setdefault(k, []).append(v)
        for k in HB_ZERO:
            if any(v != "0" for v in kv.get(k, [])):  # any other text, digits or not
                ev.F("seq %d: heartbeat %s=%s" % (s, k, ",".join(kv[k])))
        bad = [k for k in HB_KEYS if k not in kv or not all(HB_VAL.match(v) for v in kv[k])]
        if dup or bad:
            ev.I("seq %d: malformed heartbeat (duplicate keys %s, missing/non-numeric %s)"
                 % (s, sorted(dup), bad))
            continue
        sm = HB_STRICT.match(m)
        if not sm:
            ev.I("seq %d: heartbeat does not match the build-60 heartbeat format: %s" % (s, m[:100]))
            continue
        gr = sm.groups()
        # stage/errno/udc and kernel/ufs_stage/ufs_errno/sleep_ok cannot change in a held run
        consts.setdefault((gr[1], gr[-1]), []).append(s)
        g = dict(zip(("elapsed_ms", "ready", "probe_req", "probe_ok", "start_req", "container",
                      "cache_dropped", "kmsg_lost"), map(int, (gr[0],) + gr[2:-1])))
        if g["kmsg_lost"] or g["cache_dropped"]:
            ev.I("seq %d: device-side loss reported: kmsg_lost=%d cache_dropped=%d"
                 % (s, g["kmsg_lost"], g["cache_dropped"]))
        if g["ready"] == 1:
            ready_after.add(s)
            if ready_seq is None:
                ready_seq = s
            ready_seen = True
        elif ready_seen:
            ev.I("seq %d: heartbeat ready=%d after ready=1" % (s, g["ready"]))
        if base_ms is not None and abs((t_us / 1000.0 - base_ms) - g["elapsed_ms"]) > CLOCK_TOL_MS:
            ev.I("seq %d: heartbeat elapsed_ms=%d but its frame is %.0f ms after the PID1 frame"
                 % (s, g["elapsed_ms"], t_us / 1000.0 - base_ms))
        hbs.append((s, g["elapsed_ms"]))
    if len(consts) > 1:
        ev.I("heartbeat constant fields differ between heartbeats: %s"
             % "; ".join("%s at seq %s" % (" ".join(k), v[:4]) for k, v in sorted(consts.items(), key=lambda x: x[1])))
    before = [h for h in hbs if end is None or h[0] < end]
    if end is not None and before:
        els = [e for _, e in before]
        holes = []
        if els[0] > HB_PERIOD_MS + HB_TOL_MS:
            holes.append("0->%d" % els[0])
        holes += ["%d->%d" % (a, b) for a, b in zip(els, els[1:]) if not 0 < b - a <= HB_PERIOD_MS + HB_TOL_MS]
        if DEADLINE_MS - els[-1] > HB_PERIOD_MS + HB_TOL_MS:
            holes.append("%d->deadline" % els[-1])
        if holes:
            ev.I("held-state evidence incomplete: heartbeat elapsed_ms holes %s" % ", ".join(holes[:10]))
        # R4 S17: the exact build-60 cadence, heartbeat k at 15 s x k, every k up to the deadline,
        # so an altered or removed heartbeat leaves a hole even where the old 20 s rule did not
        want = (DEADLINE_MS - 1) // HB_PERIOD_MS + 1
        bad_k = [k for k, e in enumerate(els) if not HB_PERIOD_MS * k <= e <= HB_PERIOD_MS * k + HB_DRIFT_MS]
        if len(els) != want or bad_k:
            ev.I("heartbeat cadence: %d heartbeats before the deadline (build-60 writes %d, one per 15 s); "
                 "off-cadence at k=%s" % (len(els), want, bad_k[:6]))
        s0, e0 = before[0]
        if e0 > HB_INITIAL_MS or snap is None or s0 != snap + 1 or s0 in ready_after:
            ev.I("initial heartbeat (elapsed_ms=%d at seq %d) is not the ready=0 heartbeat right after the "
                 "snapshot (seq %s)" % (e0, s0, snap))
    elif end is not None:
        ev.I("no heartbeat before the deadline records")
    if ready_seq is None:
        ev.I("no heartbeat with ready=1")
    elif end is not None and ready_seq > end:
        ev.I("first ready=1 heartbeat (seq %d) is after the deadline records (seq %d)" % (ready_seq, end))
    res["heartbeats"] = len(hbs)

    # items 7 and 9 (outside the capture)
    res["runner"] = {"status": runner, "version": runner_version}
    if runner is None:
        ev.I("runner status not given")
    elif runner != "success":
        ev.I("runner reported no success (vehicle check)")
    elif not runner_version:
        ev.I("runner version not recorded")
    if static is None:
        ev.I("static checks (forbidden-call grep, section 6) not given")
    elif static != "pass":
        ev.F("static checks failed")

    # ---- host-computed results -------------------------------------------
    order_s = sorted(obs)
    hc = {}
    for c in CANDIDATES:
        i = NAMES.index(c)
        vs = [obs[s]["verdict"][i] for s in order_s]
        hc[c] = {"verdicts": {v: vs.count(v) for v in ("on", "off", "ind")},
                 "stable": "yes" if vs and len(set(vs)) == 1 else "no",
                 "cfgmismatch_samples": sum(obs[s]["mismatch"][i] for s in order_s)}
    res["candidates"] = hc
    host_changes = []
    for a, b in zip(order_s, order_s[1:]):
        for i, n in enumerate(NAMES):
            if obs[a]["verdict"][i] != obs[b]["verdict"][i]:
                host_changes.append((n, a, obs[a]["verdict"][i], b, obs[b]["verdict"][i], obs[b]["t_ms"]))
    res["changes"] = host_changes
    res["table"] = {n: [obs[s]["verdict"][i] + "!" * obs[s]["mismatch"][i] for s in order_s]
                    for i, n in enumerate(NAMES)}
    res["s0_label"] = ("state at %s (after earlier kernel init; not by itself the bootloader hand-off)"
                       % ("subsys_initcall" if first_phase == "subsys" else "late_initcall_sync"))

    # cross-check with the kernel's own summary (S6; any mismatch is INCONCLUSIVE since R4 S18)
    xc = []
    complete = tot is not None and order_s == list(range(tot[0]))
    for c in CANDIDATES:
        if "cand/" + c not in rec:
            continue
        m = rec["cand/" + c][1]
        k = {"verdicts": {"on": int(m.group(2)), "off": int(m.group(3)), "ind": int(m.group(4))},
             "stable": m.group(5), "cfgmismatch_samples": int(m.group(6))}
        if k["stable"] == "yes" and hc[c]["stable"] == "no" or (complete and k["stable"] != hc[c]["stable"]):
            xc.append("%s: kernel stable=%s, host stable=%s" % (c, k["stable"], hc[c]["stable"]))
        if complete and k != hc[c]:
            xc.append("%s: kernel %s != host %s" % (c, k, hc[c]))
    if kernel_changes is not None:
        kc = {}
        for n, a, va, b, vb, t in kernel_changes:
            kc.setdefault((n, a), (va, vb, t))
        for a, b in zip(order_s, order_s[1:]):
            for i, n in enumerate(NAMES):
                va, vb = obs[a]["verdict"][i], obs[b]["verdict"][i]
                if b == a + 1:
                    k = kc.get((n, a))
                    want = None if va == vb else (va, vb, obs[b]["t_ms"])
                    if k != want:
                        xc.append("%s s%d->s%d: kernel %s, host %s" % (n, a, b, k, want))
                else:
                    cur = va
                    for j in range(a, b):
                        k = kc.get((n, j))
                        if k:
                            if k[0] != cur:
                                xc.append("%s s%d->s%d: kernel chain broken at s%d" % (n, a, b, j))
                            cur = k[1]
                    if cur != vb:
                        xc.append("%s over the observation interval s%d..s%d: kernel ends at %s, host sees %s"
                                  % (n, a, b, cur, vb))
        for n, a, va, b, vb, t in kernel_changes:
            for s, v in ((a, va), (b, vb)):
                if s in obs and obs[s]["verdict"][NAMES.index(n)] != v:
                    xc.append("%s: kernel change s%d->s%d says s%d=%s, host sees %s"
                              % (n, a, b, s, v, obs[s]["verdict"][NAMES.index(n)]))
            if b in obs and obs[b]["t_ms"] != t:
                xc.append("%s s%d->s%d: kernel @%d, s%d t_ms=%d" % (n, a, b, t, b, obs[b]["t_ms"]))
    if not complete:
        ev.N("kernel/host count cross-check limited to stable=yes claims: observed samples %s" % order_s)
    res["crosscheck_mismatches"] = sorted(set(xc))
    if xc:
        ev.I("kernel summary contradicts the observed samples (%d mismatches; see CROSS-CHECK MISMATCH)" % len(set(xc)))

    result = "FAIL" if ev.fail else "INCONCLUSIVE" if ev.inc else "PASS"
    res.update(result=result, fail=ev.fail, inconclusive=ev.inc, notes=ev.notes)
    return res


def report(res, out=sys.stdout):
    p = lambda *a: print(*a, file=out)
    p("frames: %d; first_phase: %s; observed samples: %s; periodic observed: %d of %d (%d timed)"
      % (res["frames"], res["first_phase"], res["observed_samples"], res["periodic_observed"], PERIODIC,
         res["periodic_timed"]))
    p("s=0 is the %s" % res["s0_label"])
    if res.get("held_window_samples") is not None:
        p("held-window samples (after snapshot-complete): %s" % res["held_window_samples"])
    p("capture gaps: %s" % (res["gaps"] or "none"))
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
        p("  %s: s%d=%s -> s%d=%s @%d ms%s" % (n, a, va, b, vb, t,
                                              "" if b == a + 1 else " (observation interval s%d..s%d)" % (a, b)))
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
    ap.add_argument("--capture-log", help="the READY-only capture script's capture.log")
    ap.add_argument("--json")
    a = ap.parse_args()
    log = open(a.capture_log, encoding="utf-8", errors="replace").read() if a.capture_log else None
    res = evaluate(open(a.capture, "rb").read(), a.runner, a.runner_version, a.static, log)
    report(res)
    if a.json:
        with open(a.json, "w") as f:
            json.dump(res, f, indent=1)
    return {"PASS": 0, "FAIL": 1}.get(res["result"], 2)


if __name__ == "__main__":
    sys.exit(main())
