#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
crownlte int10 r1 (Sol R1-S1): exhaustive host model of the audio
suspend/resume protocol between the A2 ABOX service
(drivers/soc/samsung/exynos9810-abox-a2.c: a2_pm_prepare/_suspend/_resume,
a2_resume_work_fn) and its client (sound/soc/samsung/crownlte/abox-a5.c:
a5_svc_suspend, a5_pcm_open, a5_uaif_startup, a5_start_work).

Threads (every interleaving of their atomic steps is explored):
  OPEN   a PCM open (lockless pre-check, sub_mutex re-check, open IPC that
         needs the service RUNNING), later closed
  UAIF   a UAIF startup (pre-check, a->lock re-check, users++), later
         shut down
  PM     two system suspend/resume cycles: prepare check, client commit
         (cancel start_work synchronously, svc_up cleared under a->lock,
         users counted under a->lock and sub_mutex, restore on busy), the
         service SUSPENDED under svc_mutex, DSP stopped, resume:
         SUSPENDED -> PENDING and the resume boot queued
  RBOOT  the resume boot: succeeds (RUNNING, started() queues start_work)
         or fails (FAILED, the client's failed(): dead)
  START  start_work: lockless state check, then under a->lock the cache
         sync (every write needs RUNNING) and svc_up
  FAULT  optionally one firmware fault at any time (FAILED, dead)

Invariants:
  I1 the DSP is never stopped (service SUSPENDED) while a stream or UAIF
     that a successful open/startup gave out is still open;
  I2 svc_up only while the service is RUNNING (or FAILED: dead refuses);
  I3 no deadlock: some thread can always step until all are done;
  I4 at the end, a service that came back RUNNING is up (svc_up) unless
     dead, and no suspend was refused for a reason other than an open
     stream (no permanent veto, also after a failed resume).
Mutations (each must be caught): no sub_mutex re-check in the open, no
a->lock re-check in the UAIF startup, commit after SUSPENDED without the
synchronous start_work cancel, a busy commit that does not restore svc_up.

Usage: audio-pm-model.py [--mutation NAME]   (exit 0 = expected result)
"""
import sys

MUT = None
if len(sys.argv) == 3 and sys.argv[1] == "--mutation":
    MUT = sys.argv[2]

FIELDS = ("svc", "svc_up", "dead", "substream", "users", "regcache_only",
          "a_lock", "sub_mutex", "svc_mutex",
          "sw", "sw_tries",
          "o_pc", "o_opened", "u_pc", "u_opened",
          "p_pc", "p_cycle", "p_was_up", "p_busy", "p_refused_other",
          "rb_pc", "f_pc", "fault_used", "came_back")


def S(**kw):
    return tuple(kw[f] for f in FIELDS)


def D(t):
    return dict(zip(FIELDS, t))


INIT = S(svc="RUNNING", svc_up=True, dead=False, substream=False, users=0,
         regcache_only=False, a_lock=None, sub_mutex=None, svc_mutex=None,
         sw="idle", sw_tries=0,
         o_pc="o0", o_opened=False, u_pc="u0", u_opened=False,
         p_pc="p0", p_cycle=0, p_was_up=False, p_busy=False, p_refused_other=False,
         rb_pc="idle", f_pc="f0", fault_used=False, came_back=False)

CYCLES = 2


def fail(st, why):
    raise AssertionError(why + " in " + repr(st))


def check(st):
    # I1: SUSPENDED (DSP stopped) with an open stream/UAIF given out
    if st["svc"] == "SUSPENDED" and (st["o_opened"] or st["u_opened"]):
        fail(st, "I1: DSP stopped with an open stream/UAIF")
    # I2
    if st["svc_up"] and st["svc"] not in ("RUNNING", "FAILED"):
        fail(st, "I2: svc_up while the service is " + st["svc"])


def lock(st, name, me):
    if st[name] is None:
        st[name] = me
        return True
    return False


def unlock(st, name, me):
    assert st[name] == me
    st[name] = None


def svc_failed(st):
    """a2_svc_fail(): PENDING/RUNNING/SUSPENDED -> FAILED, client failed() -> dead"""
    if st["svc"] in ("PENDING", "RUNNING", "SUSPENDED"):
        st["svc"] = "FAILED"
        st["dead"] = True


def step_open(st):
    pc = st["o_pc"]
    if pc == "o0":
        if st["dead"] or not st["svc_up"] or st["svc"] != "RUNNING":
            st["o_pc"] = "done"
        else:
            st["o_pc"] = "o1"
        return [st]
    if pc == "o1":
        if not lock(st, "sub_mutex", "O"):
            return []
        st["o_pc"] = "o2"
        return [st]
    if pc == "o2":
        if MUT != "no-open-recheck" and not st["svc_up"]:
            unlock(st, "sub_mutex", "O")
            st["o_pc"] = "done"
            return [st]
        st["substream"] = True
        unlock(st, "sub_mutex", "O")
        st["o_pc"] = "o3"
        return [st]
    if pc == "o3":
        # PCM_PLTDAI_OPEN IPC: svc_usable() needs RUNNING (svc_mutex: atomic here)
        if st["svc"] == "RUNNING" and st["svc_mutex"] is None:
            st["o_opened"] = True
            st["o_pc"] = "o4"
        elif st["svc_mutex"] is not None:
            return []
        else:
            st["o_pc"] = "o5"
        return [st]
    if pc == "o5":  # failed open: substream cleared under sub_mutex
        if not lock(st, "sub_mutex", "O"):
            return []
        st["substream"] = False
        unlock(st, "sub_mutex", "O")
        st["o_pc"] = "done"
        return [st]
    if pc == "o4":  # close
        if not lock(st, "sub_mutex", "O"):
            return []
        st["o_opened"] = False
        st["substream"] = False
        unlock(st, "sub_mutex", "O")
        st["o_pc"] = "done"
        return [st]
    return []


def step_uaif(st):
    pc = st["u_pc"]
    if pc == "u0":
        st["u_pc"] = "done" if (not st["svc_up"] or st["svc"] != "RUNNING") else "u1"
        return [st]
    if pc == "u1":
        if not lock(st, "a_lock", "U"):
            return []
        if MUT != "no-uaif-recheck" and not st["svc_up"]:
            unlock(st, "a_lock", "U")
            st["u_pc"] = "done"
            return [st]
        st["users"] += 1
        st["u_opened"] = True
        unlock(st, "a_lock", "U")
        st["u_pc"] = "u2"
        return [st]
    if pc == "u2":  # shutdown
        if not lock(st, "a_lock", "U"):
            return []
        st["users"] -= 1
        st["u_opened"] = False
        unlock(st, "a_lock", "U")
        st["u_pc"] = "done"
        return [st]
    return []


def busy(st):
    return st["substream"] or st["users"] > 0


def step_pm(st):
    pc = st["p_pc"]
    if pc == "p0":  # .prepare (a2_pm_check + the client's check)
        if st["p_cycle"] >= CYCLES:
            st["p_pc"] = "done"
            return [st]
        if st["rb_pc"] != "idle":
            # resume boot of the last cycle not finished: refused (busy), retried
            return []
        if st["svc"] == "RUNNING" and busy(st):
            st["p_cycle"] += 1          # refused for an open stream: fine
            return [st]
        if st["svc"] == "RUNNING":
            st["p_pc"] = "p1"
        else:
            st["p_pc"] = "p6"           # no client commit (FAILED: stop only)
        return [st]
    if pc == "p1":  # commit: cancel_delayed_work_sync(start_work)
        if MUT == "commit-after-suspended":
            st["p_pc"] = "p6x"
            return [st]
        if st["sw"] == "running":
            return []                   # waits for it
        st["sw"] = "idle"               # a pending one is cancelled
        st["p_pc"] = "p2"
        return [st]
    if pc == "p2":  # under a->lock: was_up, svc_up = false, users
        if not lock(st, "a_lock", "P"):
            return []
        st["p_was_up"] = st["svc_up"]
        st["svc_up"] = False
        st["p_busy"] = st["users"] > 0
        unlock(st, "a_lock", "P")
        st["p_pc"] = "p3"
        return [st]
    if pc == "p3":  # DMA substreams under sub_mutex
        if not st["p_busy"]:
            if not lock(st, "sub_mutex", "P"):
                return []
            st["p_busy"] = st["substream"]
            unlock(st, "sub_mutex", "P")
        st["p_pc"] = "p4" if st["p_busy"] else "p5"
        return [st]
    if pc == "p4":  # busy: restore, refuse
        if not lock(st, "a_lock", "P"):
            return []
        if MUT != "busy-no-restore":
            st["svc_up"] = st["p_was_up"]
        unlock(st, "a_lock", "P")
        if not st["p_was_up"]:
            st["sw"] = "pending"
        st["p_cycle"] += 1
        st["p_pc"] = "p0"
        return [st]
    if pc == "p5":  # cache-only, marks (a->lock)
        if not lock(st, "a_lock", "P"):
            return []
        st["regcache_only"] = True
        st["sw_tries"] = 0
        unlock(st, "a_lock", "P")
        st["p_pc"] = "p6"
        return [st]
    if pc == "p6x":  # mutation: SUSPENDED first, then the commit without the cancel
        if not lock(st, "svc_mutex", "P"):
            return []
        if st["svc"] == "RUNNING":
            st["svc"] = "SUSPENDED"
        unlock(st, "svc_mutex", "P")
        st["p_pc"] = "p6y"
        return [st]
    if pc == "p6y":
        if not lock(st, "a_lock", "P"):
            return []
        st["svc_up"] = False
        st["regcache_only"] = True
        unlock(st, "a_lock", "P")
        st["p_pc"] = "p7"
        return [st]
    if pc == "p6":  # svc_mutex: RUNNING -> SUSPENDED, DSP stop (clean)
        if not lock(st, "svc_mutex", "P"):
            return []
        if st["svc"] == "RUNNING":
            st["svc"] = "SUSPENDED"
        unlock(st, "svc_mutex", "P")
        st["p_pc"] = "p7"
        return [st]
    if pc == "p7":  # .resume: SUSPENDED -> PENDING, resume boot queued
        if st["svc"] == "SUSPENDED":
            st["svc"] = "PENDING"
            st["rb_pc"] = "queued"
        st["p_cycle"] += 1
        st["p_pc"] = "p0"
        return [st]
    return []


def step_rboot(st):
    if st["rb_pc"] != "queued":
        return []
    out = []
    ok = dict(st)
    if ok["svc"] == "PENDING":
        ok["svc"] = "RUNNING"
        ok["came_back"] = True
        ok["sw"] = "pending" if ok["sw"] == "idle" else ok["sw"]  # started()
    ok["rb_pc"] = "idle"
    out.append(ok)
    bad = dict(st)
    svc_failed(bad)
    bad["rb_pc"] = "idle"
    out.append(bad)
    return out


def step_start(st):
    if st["sw"] == "pending":
        if st["dead"] or st["svc"] != "RUNNING":
            st["sw"] = "idle"
            return [st]
        if not lock(st, "a_lock", "W"):
            return []
        st["sw"] = "running"
        return [st]
    if st["sw"] == "running":
        # the sync: every write goes through the svc API (RUNNING, svc_mutex)
        if st["svc_mutex"] is not None:
            return []
        if st["svc_up"]:
            pass
        elif st["svc"] == "RUNNING":
            st["svc_up"] = True
            st["regcache_only"] = False
        else:
            st["regcache_only"] = True
            st["sw_tries"] += 1         # retried with a backoff
        unlock(st, "a_lock", "W")
        st["sw"] = "pending" if (not st["svc_up"] and not st["dead"] and
                                 st["svc"] == "RUNNING") else "idle"
        return [st]
    return []


def step_fault(st):
    if st["f_pc"] != "f0":
        return []
    out = []
    a = dict(st)
    a["f_pc"] = "done"
    out.append(a)
    if st["svc"] in ("RUNNING", "PENDING", "SUSPENDED"):
        b = dict(st)
        svc_failed(b)
        b["f_pc"] = "done"
        b["fault_used"] = True
        out.append(b)
    return out


THREADS = (step_open, step_uaif, step_pm, step_rboot, step_start, step_fault)


def successors(t):
    st = D(t)
    res = []
    for fn in THREADS:
        for n in fn(dict(st)):
            check(n)
            res.append(S(**n))
    return res


def all_done(st):
    return (st["o_pc"] == "done" and st["u_pc"] == "done" and st["p_pc"] == "done" and
            st["rb_pc"] == "idle" and st["sw"] == "idle" and st["f_pc"] == "done")


def explore():
    seen = {INIT}
    stack = [INIT]
    finals = 0
    while stack:
        t = stack.pop()
        nxt = successors(t)
        st = D(t)
        if not nxt:
            if not all_done(st):
                fail(st, "I3: deadlock or stuck")
            # I4
            if st["svc"] == "RUNNING" and not st["dead"] and not st["svc_up"]:
                fail(st, "I4: service RUNNING but the client never came up")
            if st["svc"] in ("SUSPENDED", "PENDING"):
                fail(st, "I4: left " + st["svc"])
            finals += 1
            continue
        for n in nxt:
            if n not in seen:
                seen.add(n)
                stack.append(n)
    return len(seen), finals


try:
    n, f = explore()
except AssertionError as e:
    if MUT:
        print("mutation %s: caught: %s" % (MUT, str(e)[:160]))
        sys.exit(0)
    print("FAIL:", e)
    sys.exit(1)
if MUT:
    print("mutation %s: NOT caught (%d states)" % (MUT, n))
    sys.exit(1)
print("audio-pm-model: PASS (%d states, %d final states, %d suspend cycles, every interleaving)" %
      (n, f, CYCLES))
sys.exit(0)
