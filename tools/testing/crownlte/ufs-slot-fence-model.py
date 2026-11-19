#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
Host model of the crownlte query guard's reserved-slot fence
(Documentation/crownlte/ufs-query-guard.md, Fix round 2; drivers/ufs/core/ufshcd.c).

Actors and their atomic steps, mirroring the kernel code on an SDB host:

  submitter  precheck+submit (ufshcd_crownlte_slot_idle() under outstanding_lock,
             then gen++, outstanding bit, doorbell, dev_cmd.complete);
             timeout -> ufshcd_clear_cmd() succeeds or fails, then the locked
             section of ufshcd_wait_for_dev_cmd(): if still pending, forget the
             waiter, and on a failed clear set the fence (fence_gen = gen) and
             schedule a forced host reset.
  controller completes the request in the slot at any time (doorbell clears),
             or never.
  completer  ufshcd_poll(): claim (under the lock: doorbell clear and bit set
             -> clear the bit; if the slot is fenced, count the claim in
             crownlte_slot_completing and snapshot gen), then
             ufshcd_compl_one_cqe() (wakes dev_cmd.complete if set), then
             release (a): under the lock, uncount and unfence only if the claim
             was fenced and fence_gen == snapshot. Two instances: a concurrent
             completer (interrupt or blk-mq poll), and the error handler's
             ufshcd_complete_requests().
  EH         start (if scheduled), hba_stop (doorbell cleared), complete
             requests (the second completer), release (b): waits until no
             fenced claim is counted, then under the lock unfences only if bit
             and doorbell are clear; then its recovery query through the normal
             submit path.

Checked on every reachable state:
  I1 no early release: a request is composed only while the doorbell and the
     outstanding bit are clear and no completer is between claim and the end
     of ufshcd_compl_one_cqe() for the slot;
  I2 a waiter is woken only by the completion of its own request;
  I3 the EH's recovery query is never refused by the fence after release (b);
  L  no wedge: from every reachable fenced state an unfenced state is reachable
     even if the controller never completes (only EH and completer steps).
Mutants (each must be caught): the round-1 logic (no fence, no EH), no EH
scheduling, release by any claim (not only a claim of the fenced request),
release at claim time, precheck
ignoring the fence, release (b) without checking the bit and doorbell,
release (b) without waiting for a counted completion.

Note: the generation compare in release (a) is redundant once only a claim made
while the fence was already set can release it (no submission is possible while
fenced, so fence_gen cannot change under a counted claim); a mutant without it
is equivalent and survives, so it is not listed. The kernel keeps it as defence.

Prints one PASS/FAIL line per configuration; exit 0 only if the model passes
and every mutant fails.
"""
import sys
from collections import deque

MAX_SUB = 3      # submissions by the normal submitter
MAX_EH = 4       # EH runs (each fence schedules one)

# state: (db, outst, dcc, fence, gen, sub, irq, ehc, eh, eh_sched, nsub, neh, rgen)
#   db/outst/dcc/fence: gen or None; sub: None | ('w', g, who) ; irq/ehc: None |
#   ('cl', snap, g) | ('cp', snap); eh: 'idle'|'started'|'stopped'|'completing'|
#   'completed'|'released'|'recovering'; rgen: gen when the EH stopped the controller


def busy(s, m):
    db, outst, dcc, fence = s[0], s[1], s[2], s[3]
    if m in ('round1', 'nofencecheck'):
        return outst is not None or db is not None
    return fence is not None or outst is not None or db is not None


def steps(s, m, allow_ctrl=True):
    """yield (label, newstate, violation-or-None)"""
    db, outst, dcc, fence, gen, sub, irq, ehc, eh, eh_sched, nsub, neh, rgen = s

    def mk(**kw):
        d = dict(db=db, outst=outst, dcc=dcc, fence=fence, gen=gen, sub=sub, irq=irq,
                 ehc=ehc, eh=eh, eh_sched=eh_sched, nsub=nsub, neh=neh, rgen=rgen)
        d.update(kw)
        return (d['db'], d['outst'], d['dcc'], d['fence'], d['gen'], d['sub'], d['irq'],
                d['ehc'], d['eh'], d['eh_sched'], d['nsub'], d['neh'], d['rgen'])

    def submit(who, **extra):
        # precheck (under outstanding_lock) then compose and submit
        if busy(s, m):
            return None, 'refused'
        v = None
        if db is not None or outst is not None:
            v = 'I1: composed while the controller owns the slot'
        for c in (irq, ehc):
            if c is not None and c[0] == 'cl':
                v = 'I1: composed while a completion of the old request is in progress'
        g = gen + 1
        return mk(db=g, outst=g, dcc=g, gen=g, sub=('w', g, who), **extra), v

    # --- normal submitter
    if sub is None and nsub < MAX_SUB and eh not in ('recovering',):
        ns, v = submit('user', nsub=nsub + 1)
        if ns is not None:
            yield 'submit', ns, v
    # --- EH recovery query (after release (b))
    if eh == 'released' and sub is None:
        if busy(s, m):
            if fence is not None and fence <= rgen:
                yield 'eh-recovery', mk(eh='idle'), 'I3: recovery query refused by a fence from before the reset'
            elif fence is not None:
                # a request submitted after release (b) failed again: its own
                # fence scheduled another EH run; this run's recovery fails
                yield 'eh-recovery-refused-new-fence', mk(eh='idle'), None
            else:
                yield 'eh-recovery', mk(eh='idle'), 'I3: recovery query refused after reset (busy without fence)'
        else:
            ns, v = submit('eh', eh='recovering')
            yield 'eh-recovery', ns, v
    # --- submitter timeout paths
    if sub is not None:
        g, who = sub[1], sub[2]
        done_eh = 'idle' if who == 'eh' else eh
        # clear succeeds: controller releases the slot (or had already finished)
        if db == g or db is None:
            if outst == g:
                yield 'timeout-clear-ok', mk(db=None if db == g else db, outst=None, dcc=None,
                                             sub=None, eh=done_eh), None
            else:
                yield 'timeout-clear-ok-retry', mk(db=None if db == g else db), None
        # clear fails: the doorbell stays set
        if db == g:
            if outst == g:
                nf = fence if m in ('round1', 'nofencecheck_nofence') else g
                if m == 'round1':
                    nf = None
                sched = eh_sched
                if m not in ('round1', 'noeh'):
                    sched = True
                yield 'timeout-clear-fail', mk(dcc=None, fence=nf, eh_sched=sched, sub=None,
                                               eh=done_eh), None
            else:
                yield 'timeout-clear-fail-retry', s, None
    # --- controller completion
    if allow_ctrl and db is not None:
        yield 'ctrl-complete', mk(db=None), None

    # --- completers
    def completer(c, name, **kw):
        if c is None:
            return
        if c[0] == 'cl':
            snap, g, f = c[1], c[2], c[3]
            v = None
            nsub_, ndcc = sub, dcc
            neh_ = kw.get('eh', eh)
            if dcc is not None:
                if dcc != g:
                    v = 'I2: waiter of request %d woken by the completion of request %d' % (dcc, g)
                nsub_, ndcc = None, None
                if sub is not None and sub[2] == 'eh':
                    neh_ = 'idle'
            nc = ('cp', snap, f)
            d = dict(sub=nsub_, dcc=ndcc)
            d[name] = nc
            if 'eh' in kw or neh_ != eh:
                d['eh'] = neh_
            yield name + '-compl', mk(**d), v
        else:
            snap, f = c[1], c[2]
            nf = fence
            if m == 'anyclaim':
                nf = None
            elif m != 'atclaim' and f and fence is not None and fence == snap:
                nf = None
            d = {name: None, 'fence': nf}
            if name == 'ehc':
                d['eh'] = 'completed'
            yield name + '-release', mk(**d), None

    def claim(name, **kw):
        if outst is not None and db is None:
            nf = fence
            f = fence is not None
            if m == 'atclaim' and f and fence == gen:
                nf = None
            d = {name: ('cl', gen, outst, f), 'outst': None, 'fence': nf}
            d.update(kw)
            return mk(**d)
        return None

    if irq is None:
        ns = claim('irq')
        if ns is not None:
            yield 'irq-claim', ns, None
    else:
        yield from completer(irq, 'irq')
    # --- EH
    if eh == 'idle' and eh_sched and neh < MAX_EH:
        yield 'eh-start', mk(eh='started', eh_sched=False, neh=neh + 1), None
    if eh == 'started':
        yield 'eh-stop', mk(db=None, eh='stopped', rgen=gen), None
    if eh == 'stopped':
        ns = claim('ehc', eh='completing')
        if ns is not None:
            yield 'eh-claim', ns, None
        else:
            yield 'eh-nothing-to-complete', mk(eh='completed'), None
    if eh == 'completing' and ehc is not None:
        yield from completer(ehc, 'ehc')
    # release (b) waits until no fenced claim is counted (crownlte_slot_completing)
    counted = irq is not None and irq[-1]
    if eh == 'completed' and (not counted or m == 'nowait'):
        nf = fence
        if m == 'bnocheck':
            nf = None
        elif outst is None and db is None:
            nf = None
        yield 'eh-release-b', mk(fence=nf, eh='released'), None


def run(m):
    init = (None, None, None, None, 0, None, None, None, 'idle', False, 0, 0, 0)
    seen = {init: None}
    q = deque([init])
    violations = []
    edges = {}
    while q:
        s = q.popleft()
        out = []
        for label, ns, v in steps(s, m):
            if v:
                violations.append((v, s, label))
            out.append(ns)
            if ns not in seen:
                seen[ns] = (s, label)
                q.append(ns)
        edges[s] = out
    # liveness: from each fenced state, can we reach an unfenced one without
    # controller completions? (round1 has no fence: busy = bit or doorbell)
    wedges = 0
    for s in seen:
        stuck = (s[3] is not None) if m != 'round1' else (s[1] is not None and s[5] is None)
        if not stuck:
            continue
        if s[9] and s[11] >= MAX_EH:
            continue    # EH run pending beyond the model bound: not a wedge
        ok = False
        seen2 = {s}
        q2 = deque([s])
        while q2 and not ok:
            x = q2.popleft()
            for _, y, _ in steps(x, m, allow_ctrl=False):
                fenced = (y[3] is not None) if m != 'round1' else (y[1] is not None and y[5] is None)
                # an EH run is pending but the model's EH-run bound is used up:
                # the real EH runs (bound artifact, not a wedge)
                if not fenced or (y[9] and y[11] >= MAX_EH):
                    ok = True
                    break
                if y not in seen2:
                    seen2.add(y)
                    q2.append(y)
        if not ok:
            wedges += 1
            if wedges == 1:
                violations.append(('L: wedge, fenced state with no path to release', s, '-'))
    return len(seen), violations, wedges


def main():
    ok = True
    n, v, w = run('model')
    good = not v and not w
    print('ufs-slot-fence-model: %s (%d states, %d violations, %d wedged states)' %
          ('PASS' if good else 'FAIL', n, len(v), w))
    for x in v[:5]:
        print('  ', x[0], 'after', x[2], 'in', x[1])
    ok &= good
    mutants = ['round1', 'noeh', 'anyclaim', 'atclaim', 'nofencecheck', 'bnocheck', 'nowait']
    killed = 0
    for m in mutants:
        n, v, w = run(m)
        caught = bool(v) or bool(w)
        killed += caught
        print('mutant %-13s %s: %d states, %d violations, %d wedged; first: %s' %
              (m, 'killed' if caught else 'SURVIVED', n, len(v), w, v[0][0] if v else '-'))
    print('ufs-slot-fence-model mutants: %d/%d killed' % (killed, len(mutants)))
    ok &= killed == len(mutants)
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
