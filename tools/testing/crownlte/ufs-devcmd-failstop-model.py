#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
Host model of the crownlte query guard's fail-stop rule for the reserved
device-management slot (Documentation/crownlte/ufs-query-guard.md section 11;
drivers/ufs/core/ufshcd.c, diagnostic hosts, SDB).

Actors and their separate atomic steps:
  submitters A and B   (one holds dev_cmd.lock at a time, across the wait)
      lock -> check (ufshcd_crownlte_slot_idle(), under outstanding_lock:
      outstanding or doorbell bit set -> panic) -> compose (descriptors) ->
      ring (outstanding bit, doorbell, dev_cmd.complete) -> wait.
      Timeout -> ufshcd_clear_cmd(): succeeds (controller drops the request)
      or fails (its last poll saw the doorbell set). Then the locked section
      of ufshcd_wait_for_dev_cmd(): bit already claimed -> wait again for the
      delivery; bit pending and clear succeeded -> drop it (-EAGAIN); bit
      pending and clear failed -> re-read the doorbell under the same lock:
      cleared -> late completion, claim it and deliver to itself; still set
      -> panic, with dev_cmd.lock still held.
  controller  clears the doorbell (completes) at any time, or never.
  IRQ, poll   ufshcd_poll(): claim under outstanding_lock (doorbell clear,
      bit set -> clear the bit), then deliver (complete dev_cmd.complete).
  stop        one ufshcd_hba_stop() at any time (the error handler does not
      hold dev_cmd.lock): succeeds (doorbell cleared) or fails (doorbell
      unchanged); a failed stop with the slot doorbell set panics.

Properties:
  P1 nothing is composed into a slot the controller may own (doorbell or bit
     set) or while an old completion is between claim and delivery;
  P2 a late completion never triggers panic (panic only with the doorbell set);
  P3 a waiter is delivered only its own request's completion;
  P4 after a failed clear with the bit pending and the doorbell set, the next
     step is panic (no composition, no return);
  P5 a failed stop with the slot doorbell set panics;
  P6 a request is claimed at most once;
  T  no stuck state (every non-final state has a step).
Mutants, each must break its intended property: noreread (P2), nopanic (P4),
noclaim (P3), nostoppanic (P5), split (P6: re-read and claim not atomic with
the completers' claim).
Exit 0 only if the model passes and every mutant breaks its own property.
"""
import sys
from collections import deque

K = 2   # requests per submitter

FIELDS = ('lock', 'pa', 'pb', 'na', 'nb', 'db', 'outst', 'dcc', 'irq', 'poll',
          'stopped', 'panic', 'nid', 'claimed')


def steps(s, m):
    st = dict(zip(FIELDS, s))
    out = []

    def mk(**kw):
        d = dict(st)
        d.update(kw)
        return tuple(d[f] for f in FIELDS)

    if st['panic']:
        return out

    for me in ('a', 'b'):
        ph = st['p' + me]
        n = st['n' + me]
        pkey, nkey = 'p' + me, 'n' + me
        if ph == 'idle' and n < K and st['lock'] is None:
            out.append(('lock-' + me, mk(lock=me, **{pkey: 'locked'}), None))
        if ph == 'locked':
            if st['outst'] is not None or st['db'] is not None:
                # the slot may be owned: panic (never reached in the model)
                out.append(('check-panic-' + me, mk(panic=True), None))
            else:
                out.append(('check-' + me, mk(**{pkey: 'checked'}), None))
        if ph == 'checked':
            v = None
            if st['db'] is not None or st['outst'] is not None:
                v = 'P1: composed while the controller may own the slot'
            for c in (st['irq'], st['poll']):
                if c is not None:
                    v = 'P1: composed while an old completion is being delivered'
            out.append(('compose-' + me, mk(**{pkey: 'composed'}), v))
        if ph == 'composed':
            nid = st['nid'] + 1
            out.append(('ring-' + me, mk(db=nid, outst=nid, dcc=nid, nid=nid,
                                          **{pkey: ('wait', nid)}), None))
        if isinstance(ph, tuple) and ph[0] == 'wait':
            rid = ph[1]
            # clear succeeds: the controller drops the request
            if st['db'] in (rid, None):
                out.append(('clear-ok-' + me, mk(db=None if st['db'] == rid else st['db'],
                                                 **{pkey: ('clearok', rid)}), None))
            # clear fails: its last poll saw the doorbell set
            if st['db'] == rid:
                out.append(('clear-fail-' + me, mk(**{pkey: ('clearfail', rid)}), None))
        if isinstance(ph, tuple) and ph[0] == 'clearok':
            rid = ph[1]
            if st['outst'] == rid:
                out.append(('eagain-' + me, mk(outst=None, dcc=None, lock=None,
                                               **{pkey: 'idle', nkey: n + 1}), None))
            else:
                out.append(('rewait-' + me, mk(**{pkey: ('wait2', rid)}), None))
        if isinstance(ph, tuple) and ph[0] == 'clearfail':
            rid = ph[1]
            if st['outst'] == rid:
                if m == 'split':
                    # re-read without the lock: decide, claim in a later step
                    if st['db'] is None:
                        out.append(('lateread-' + me, mk(**{pkey: ('late', rid)}), None))
                    else:
                        out.append(('lost-' + me, mk(panic=True), None))
                elif m == 'nopanic':
                    # upstream: forget the waiter, return -ETIMEDOUT, drop the lock
                    v = 'P4: failed clear with the doorbell set did not panic' if st['db'] is not None else None
                    out.append(('timeout-' + me, mk(dcc=None, lock=None,
                                                    **{pkey: 'idle', nkey: n + 1}), v))
                elif st['db'] is not None or m == 'noreread':
                    v = None if st['db'] is not None else 'P2: panic on a late completion'
                    out.append(('lost-' + me, mk(panic=True), v))
                else:
                    # late completion: claim under the lock, deliver to itself
                    cl = st['claimed'] + (rid,)
                    v = 'P6: request claimed twice' if rid in st['claimed'] else None
                    nout = st['outst'] if m == 'noclaim' else None
                    cl2 = st['claimed'] if m == 'noclaim' else cl
                    out.append(('late-' + me, mk(outst=nout, dcc=None, lock=None, claimed=cl2,
                                                 **{pkey: 'idle', nkey: n + 1}), v))
            else:
                out.append(('rewait-' + me, mk(**{pkey: ('wait2', rid)}), None))
        if isinstance(ph, tuple) and ph[0] == 'late':
            rid = ph[1]
            v = 'P6: request claimed twice' if rid in st['claimed'] else None
            out.append(('lateclaim-' + me, mk(outst=None, dcc=None, lock=None,
                                              claimed=st['claimed'] + (rid,),
                                              **{pkey: 'idle', nkey: n + 1}), v))
    # controller
    if st['db'] is not None:
        out.append(('ctrl-complete', mk(db=None), None))
    # completers
    for c in ('irq', 'poll'):
        cs = st[c]
        if cs is None and st['outst'] is not None and st['db'] is None:
            rid = st['outst']
            v = 'P6: request claimed twice' if rid in st['claimed'] else None
            out.append((c + '-claim', mk(**{c: rid, 'outst': None,
                                            'claimed': st['claimed'] + (rid,)}), v))
        if cs is not None:
            d = {c: None}
            v = None
            if st['dcc'] is not None:
                if st['dcc'] != cs:
                    v = 'P3: waiter of %d delivered the completion of %d' % (st['dcc'], cs)
                for me in ('a', 'b'):
                    ph = st['p' + me]
                    if isinstance(ph, tuple) and ph[1] == st['dcc'] and ph[0] in ('wait', 'wait2', 'clearok', 'clearfail'):
                        d['p' + me] = 'idle'
                        d['n' + me] = st['n' + me] + 1
                        d['lock'] = None
                d['dcc'] = None
            out.append((c + '-deliver', mk(**d), v))
    # one ufshcd_hba_stop()
    if not st['stopped']:
        out.append(('stop-ok', mk(db=None, stopped=True), None))
        if st['db'] is not None and m != 'nostoppanic':
            out.append(('stop-fail-panic', mk(stopped=True, panic=True), None))
        elif st['db'] is not None:
            out.append(('stop-fail', mk(stopped=True), 'P5: failed stop with the slot doorbell set did not panic'))
        else:
            out.append(('stop-fail', mk(stopped=True), None))
    return [(l, ns, v) for (l, ns, v) in out if ns != s]


def final(s):
    st = dict(zip(FIELDS, s))
    return st['panic'] or (st['pa'] == 'idle' and st['pb'] == 'idle' and
                           st['na'] == K and st['nb'] == K and
                           st['irq'] is None and st['poll'] is None)


def run(m):
    init = (None, 'idle', 'idle', 0, 0, None, None, None, None, None, False, False, 0, ())
    seen = {init}
    q = deque([init])
    viol = []
    while q:
        s = q.popleft()
        succ = steps(s, m)
        if not succ and not final(s):
            viol.append(('T: stuck', '-', s))
        for label, ns, v in succ:
            if v:
                viol.append((v, label, s))
            if ns not in seen:
                seen.add(ns)
                q.append(ns)
    return len(seen), viol


INTENDED = {'noreread': 'P2', 'nopanic': 'P4', 'noclaim': 'P3',
            'nostoppanic': 'P5', 'split': 'P6'}


def main():
    n, v = run('model')
    good = not v
    print('ufs-devcmd-failstop-model: %s (%d states, %d violations)' %
          ('PASS' if good else 'FAIL', n, len(v)))
    for x in v[:5]:
        print('  ', x[0], 'after', x[1], 'in', x[2])
    ok = 0
    for mu, prop in INTENDED.items():
        n, v = run(mu)
        hit = [x for x in v if x[0].startswith(prop)]
        ok += bool(hit)
        print('mutant %-12s %s: %d states, %d violations, %d of %s; first: %s' %
              (mu, 'killed' if hit else 'SURVIVED', n, len(v), len(hit), prop,
               hit[0][0] if hit else (v[0][0] if v else '-')))
    print('ufs-devcmd-failstop-model mutants: %d/%d killed by their intended property' %
          (ok, len(INTENDED)))
    return 0 if good and ok == len(INTENDED) else 1


if __name__ == '__main__':
    sys.exit(main())
