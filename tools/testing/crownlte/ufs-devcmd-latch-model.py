#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
Host model of the crownlte query guard's terminal device-management latch
(Documentation/crownlte/ufs-query-guard.md section 10; drivers/ufs/core/ufshcd.c,
diagnostic hosts, SDB).

Actors, atomic steps as in the kernel:
  user       entry pre-check (ufshcd_crownlte_slot_idle() under outstanding_lock):
             latch set -> -EIO; slot bit or doorbell set -> set latch, -EIO;
             else compose and submit (doorbell, bit, dev_cmd.complete).
             Timeout: ufshcd_clear_cmd() succeeds (controller releases) or fails
             (doorbell stays); then the locked section of ufshcd_wait_for_dev_cmd():
             if the bit is still pending, forget the waiter and, on a failed
             clear, set the latch.
  controller completes the request at any time, or never; after a failed stop
             it is "not quiesced" and may still fetch the slot.
  completer  ufshcd_poll(): claim (doorbell clear, bit set -> clear the bit),
             then ufshcd_compl_one_cqe() (wakes dev_cmd.complete if set).
  EH         one run (may start at any time): up to R host resets, each:
             ufshcd_hba_stop() (succeeds: doorbell cleared; or fails: controller
             not quiesced -> latch), forced completion, then up to N NOP OUT
             attempts through the same entry pre-check; all attempts failed ->
             next reset; resets exhausted -> UFSHCD_STATE_ERROR.

Checked:
  P1 the latch is set at most once and never cleared;
  P2 after the latch no request is composed (the slot is not touched);
  P3 nothing is composed while the controller may own the slot: bit or doorbell
     set, controller not quiesced, or an old completion between claim and the
     end of ufshcd_compl_one_cqe();
  P4 a waiter is woken only by its own request's completion;
  T  every path terminates: the reachable graph (waiting self-loops removed:
     they wait for another actor's step) has no cycle and no stuck state, and
     stays finite (more than STATE_CAP states = unbounded growth).
Mutants (each must be caught): release after the latch, slot touched after
the latch, no latch on a failed clear, no latch on a failed stop; and, to show
the termination check is not vacuous, an EH whose reset retries never run out.
Exit 0 only if the model passes and every mutant is caught.
"""
import sys
from collections import deque

U = 2   # user requests
R = 2   # host reset retries in the EH run
N = 2   # NOP OUT attempts per probe
STATE_CAP = 50000   # the passing model has under 1000 states

# state: (latch, db, outst, zombie, dcc, sub, cl, eh, tries, nops, nsub, nid, ehrun)
FIELDS = ('latch', 'db', 'outst', 'zombie', 'dcc', 'sub', 'cl', 'eh', 'tries', 'nops',
          'nsub', 'nid', 'ehrun')


def steps(s, m):
    st = dict(zip(FIELDS, s))

    def mk(**kw):
        d = dict(st)
        d.update(kw)
        return tuple(d[f] for f in FIELDS)

    out = []

    def entry(who, consumed):
        """pre-check then compose+submit; returns (newstate, violation)"""
        latch_check = m != 'touch'
        if latch_check and st['latch']:
            return mk(**consumed), None                     # -EIO
        if st['outst'] is not None or st['db'] is not None:
            return mk(latch=True, **consumed), None         # set latch, -EIO
        v = None
        if st['latch']:
            v = 'P2: slot touched after the latch'
        elif st['zombie']:
            v = 'P3: composed while the controller is not quiesced'
        elif st['cl'] is not None:
            v = 'P3: composed while an old completion is in progress'
        nid = st['nid'] + 1
        d = dict(consumed)
        d.update(db=nid, outst=nid, dcc=nid, sub=('w', nid, who), nid=nid)
        return mk(**d), v

    # user
    if st['sub'] is None and st['nsub'] < U and st['eh'] != 'probewait':
        out.append(('user-entry',) + entry('user', {'nsub': st['nsub'] + 1}))
    # waiter timeouts
    if st['sub'] is not None:
        _, rid, who = st['sub']
        back = {'eh': 'probe'} if who == 'eh' else {}
        # clear succeeds (controller releases; not when it is not quiesced)
        if st['db'] == rid and not st['zombie']:
            if st['outst'] == rid:
                out.append(('timeout-clear-ok', mk(db=None, outst=None, dcc=None, sub=None, **back), None))
            else:
                out.append(('timeout-clear-ok-retry', mk(db=None), None))
        if st['db'] is None and st['outst'] == rid:
            out.append(('timeout-clear-ok-done', mk(outst=None, dcc=None, sub=None, **back), None))
        # clear fails
        if st['db'] == rid and st['outst'] == rid:
            nl = st['latch'] if m == 'noclear' else True
            out.append(('timeout-clear-fail', mk(dcc=None, sub=None, latch=nl, **back), None))
    # controller completes
    if st['db'] is not None and not st['zombie']:
        out.append(('ctrl-complete', mk(db=None), None))
    # completer
    if st['cl'] is None and st['outst'] is not None and st['db'] is None:
        out.append(('claim', mk(cl=st['outst'], outst=None), None))
    if st['cl'] is not None:
        v = None
        d = {'cl': None}
        if st['dcc'] is not None:
            if st['dcc'] != st['cl']:
                v = 'P4: waiter %d woken by the completion of %d' % (st['dcc'], st['cl'])
            d.update(dcc=None, sub=None)
            if st['sub'] is not None and st['sub'][2] == 'eh':
                d['eh'] = 'done'            # NOP OUT succeeded: operational
        if m == 'release':
            d['latch'] = False
        out.append(('compl', mk(**d), v))
    # EH
    if st['eh'] == 'idle' and not st['ehrun']:
        out.append(('eh-start', mk(eh='stop', tries=R, ehrun=True), None))
    if st['eh'] == 'stop':
        nl = st['latch'] if m == 'nostop' else True
        out.append(('stop-ok', mk(db=None, zombie=False, eh='forcecompl',
                                  latch=False if m == 'release' else st['latch']), None))
        out.append(('stop-fail', mk(zombie=True, eh='forcecompl', latch=nl), None))
    if st['eh'] == 'forcecompl' and st['cl'] is None:
        d = {'eh': 'probe', 'nops': N}
        v = None
        if st['outst'] is not None and st['db'] is None:
            d['outst'] = None
            if st['dcc'] is not None:
                if st['dcc'] != st['outst']:
                    v = 'P4: waiter %d woken by the completion of %d' % (st['dcc'], st['outst'])
                d.update(dcc=None, sub=None)
        out.append(('eh-forced-completion', mk(**d), v))
    if st['eh'] == 'probe' and st['sub'] is None:
        if st['nops'] == 0:
            if st['tries'] > 1 or m == 'unbounded':
                nt = st['tries'] if m == 'unbounded' else st['tries'] - 1
                out.append(('probe-failed-retry', mk(eh='stop', tries=nt), None))
            else:
                out.append(('probe-failed-error', mk(eh='done'), None))
        else:
            ns, v = entry('eh', {'nops': st['nops'] - 1, 'eh': 'probewait'})
            nd = dict(zip(FIELDS, ns))
            if nd['sub'] is None:           # refused (-EIO): next attempt
                ns = tuple({**nd, 'eh': 'probe'}[f] for f in FIELDS)
            out.append(('eh-nop-out', ns, v))
    # drop pure self-loops (waiting for another actor)
    return [(l, ns, v) for (l, ns, v) in out if ns != s]


def run(m):
    init = (False, None, None, False, None, None, None, 'idle', 0, 0, 0, 0, False)
    seen = {init}
    q = deque([init])
    edges = {}
    viol = []
    while q:
        if len(seen) > STATE_CAP:
            # request ids grow with every attempt: an unbounded retry loop
            viol.append(('T: unbounded state growth (path does not terminate)', '-', None))
            return len(seen), viol
        s = q.popleft()
        succ = steps(s, m)
        edges[s] = [ns for _, ns, _ in succ]
        for label, ns, v in succ:
            if v:
                viol.append((v, label, s))
            if s[0] and not ns[0]:
                viol.append(('P1: latch cleared', label, s))
            if ns not in seen:
                seen.add(ns)
                q.append(ns)
        st = dict(zip(FIELDS, s))
        busy = st['sub'] is not None or st['eh'] not in ('idle', 'done') or st['cl'] is not None
        if not succ and busy:
            viol.append(('T: stuck', '-', s))
    # cycle check (iterative DFS)
    color = {}
    cyc = 0
    for root in seen:
        if root in color:
            continue
        stack = [(root, iter(edges[root]))]
        color[root] = 1
        while stack:
            node, it = stack[-1]
            nxt = next(it, None)
            if nxt is None:
                color[node] = 2
                stack.pop()
                continue
            c = color.get(nxt, 0)
            if c == 1:
                cyc += 1
            elif c == 0:
                color[nxt] = 1
                stack.append((nxt, iter(edges[nxt])))
    if cyc:
        viol.append(('T: cycle (path does not terminate)', '-', None))
    return len(seen), viol


def main():
    n, v = run('model')
    good = not v
    print('ufs-devcmd-latch-model: %s (%d states, %d violations)' % ('PASS' if good else 'FAIL', n, len(v)))
    for x in v[:5]:
        print('  ', x[0], 'after', x[1], 'in', x[2])
    killed = 0
    mutants = ['release', 'touch', 'noclear', 'nostop', 'unbounded']
    for mu in mutants:
        n, v = run(mu)
        killed += bool(v)
        print('mutant %-8s %s: %d states, %d violations; first: %s' %
              (mu, 'killed' if v else 'SURVIVED', n, len(v), v[0][0] if v else '-'))
    print('ufs-devcmd-latch-model mutants: %d/%d killed' % (killed, len(mutants)))
    return 0 if good and killed == len(mutants) else 1


if __name__ == '__main__':
    sys.exit(main())
