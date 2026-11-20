#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
Host model of the crownlte query guard's fail-stop rule for the reserved
device-management slot (Documentation/crownlte/ufs-query-guard.md sections
11-13; drivers/ufs/core/ufshcd.c, diagnostic hosts, SDB).

Every step below is a separate atomic transition:
  submitters A and B (one holds dev_cmd.lock at a time, from lock until its
      own return; B also stands for the error handler's recovery NOP OUT)
      lock -> check (ufshcd_crownlte_slot_idle(): bit or doorbell set ->
      panic) -> compose -> ring (bit, dev_cmd.complete published; the
      doorbell only if the controller is enabled) -> wait.
      Woken: once its completion has been signalled, the waiter consumes it
      (dev_cmd.complete = NULL, OCS, response) and returns - a separate step
      from the signal, with dev_cmd.lock held until then.
      Timeout -> ufshcd_clear_cmd(): succeeds (doorbell clear) or fails (its
      last poll saw the doorbell set); a completion may be signalled while
      the waiter is inside it. Then the locked section: bit claimed by someone
      else -> wait again (an already signalled completion is consumed at once,
      as wait_for_completion_timeout() returns at once); bit pending and clear
      succeeded -> drop it (dev_cmd.complete = NULL), return -EAGAIN; bit
      pending, clear failed -> re-read the doorbell under the lock: set ->
      panic (dev_cmd.lock still held); clear -> late completion: claim, keep
      dev_cmd.complete published, ufshcd_compl_one_cqe() (signal) outside the
      lock, then wait again and consume.
  controller  clears the doorbell at any time (or never) while enabled.
  IRQ, poll   ufshcd_poll(): claim (doorbell clear, bit set -> clear the
      bit), then signal (complete(dev_cmd.complete) if published) as a
      separate step.
  LU reset    (once) the SDB LU-reset handler for LUN 0: claim the bit
      whatever the doorbell, ufshcd_clear_cmd(): success -> signal; failure
      -> separate step: doorbell still set -> put the bit back; else signal.
  stop        (once) ufshcd_hba_stop() split in two: write HCE=0 (doorbell
      cleared; or the disable does not take), and a later poll of HCE that
      may observe a newer state; a competing re-enable (HCE=1) can run in
      between. The stop never panics (round 5).

Properties:
  P0 the pre-check never panics (an unexpected pre-check panic is a failure);
  P1 nothing is composed while the doorbell or bit is set, a claimed
     completion (IRQ, poll, LU reset) is not yet signalled, or a signalled
     completion is not yet consumed;
  P2 every panic is justified: it is the waiter decision for its own pending
     request after its own failed clear, with its doorbell set right then;
  P3 a waiter is signalled only for its own request, at most once;
  P4 after a failed clear, bit pending, doorbell set, the next step is panic;
  P7 every waiter return (consume, -EAGAIN, and any mutant's return) happens
     with its request neither claimed-but-unsignalled, nor pending, nor in
     the doorbell;
  T  dead-end check: every reachable state that is neither final (all
     requests returned and no completion in flight) nor panicked has at
     least one step. It is not a liveness or fairness proof.
Mutants: noreread (intended P2), nopanic (P4), noclaim (P3), split (P3),
stalestop (P2: the round-4 stop check panicking on a newer run's request),
earlyreturn (P7: a waiter returning while a claimed completion is still to
be signalled). Each line reports every property the mutant hits.
Acceptance: the model has no violation, and each mutant hits its intended
property. Exit 0 only then.
"""
import sys
from collections import deque

K = 2   # requests per submitter (B is also the EH's NOP OUT)

FIELDS = ('lock', 'pa', 'pb', 'na', 'nb', 'hce', 'db', 'outst', 'dcc', 'sig', 'irq', 'poll',
          'lu', 'lurun', 'stop', 'panic', 'nid', 'signalled')


def steps(s, m):
    st = dict(zip(FIELDS, s))
    out = []

    def mk(**kw):
        d = dict(st)
        d.update(kw)
        return tuple(d[f] for f in FIELDS)

    if st['panic']:
        return out

    def ret(me, rid, extra):
        """every waiter return goes through here (P7)"""
        v = None
        held = [c for c in (st['irq'], st['poll']) if c == rid]
        if st['lu'] is not None and st['lu'][1] == rid:
            held.append(rid)
        o = extra.get('outst', st['outst'])
        d = extra.get('db', st['db'])
        if held or o == rid or d == rid:
            v = 'P7: waiter of %d returned while its request is still owned or unsignalled' % rid
        dd = dict(extra)
        dd.update({'p' + me: 'idle', 'n' + me: st['n' + me] + 1, 'lock': None})
        return mk(**dd), v

    def signal(rid, extra):
        """complete(dev_cmd.complete) for the completion of rid; no return"""
        v = None
        d = dict(extra)
        if rid in st['signalled']:
            v = 'P3: request %d signalled twice' % rid
        d['signalled'] = st['signalled'] + (rid,)
        if st['dcc'] is not None:
            if st['dcc'] != rid:
                v = 'P3: waiter of %d signalled with the completion of %d' % (st['dcc'], rid)
            d['sig'] = rid
        return mk(**d), v

    for me in ('a', 'b'):
        ph = st['p' + me]
        pk = 'p' + me
        if ph == 'idle' and st['n' + me] < K and st['lock'] is None:
            out.append(('lock-' + me, mk(lock=me, **{pk: 'locked'}), None))
        if ph == 'locked':
            if st['outst'] is not None or st['db'] is not None:
                out.append(('check-panic-' + me, mk(panic=True), 'P0: unexpected pre-check panic'))
            else:
                out.append(('check-' + me, mk(**{pk: 'checked'}), None))
        if ph == 'checked':
            v = None
            if (st['db'] is not None or st['outst'] is not None or st['irq'] is not None or
                    st['poll'] is not None or st['lu'] is not None or st['sig'] is not None):
                v = 'P1: composed while the slot may be owned or a completion is in flight'
            out.append(('compose-' + me, mk(**{pk: 'composed'}), v))
        if ph == 'composed':
            nid = st['nid'] + 1
            out.append(('ring-' + me, mk(db=nid if st['hce'] else None, outst=nid, dcc=nid,
                                          nid=nid, **{pk: ('wait', nid)}), None))
        if not isinstance(ph, tuple):
            continue
        kind, rid = ph
        if kind == 'wait':
            if st['sig'] == rid:
                # woken: consume (dev_cmd.complete = NULL) and return
                ns, v = ret(me, rid, {'dcc': None, 'sig': None})
                out.append(('consume-return-' + me, ns, v))
            if st['db'] != rid:
                out.append(('clear-ok-' + me, mk(**{pk: ('clearok', rid)}), None))
            else:
                out.append(('clear-ok-' + me, mk(db=None, **{pk: ('clearok', rid)}), None))
                out.append(('clear-fail-' + me, mk(**{pk: ('clearfail', rid)}), None))
        elif kind == 'clearok':
            if st['outst'] == rid:
                ns, v = ret(me, rid, {'outst': None, 'dcc': None})
                out.append(('eagain-' + me, ns, v))
            else:
                out.append(('rewait-' + me, mk(**{pk: ('wait', rid)}), None))
        elif kind == 'clearfail':
            if st['outst'] == rid:
                if m == 'nopanic':
                    ns, v = ret(me, rid, {'dcc': None})
                    if st['db'] is not None:
                        v = 'P4: failed clear with the doorbell set did not panic'
                    out.append(('timeout-' + me, ns, v))
                elif m == 'split':
                    out.append(('late-decided-' + me, mk(**{pk: ('lateread', rid)}), None)
                               if st['db'] is None else ('lost-' + me, mk(panic=True), None))
                elif st['db'] is not None:
                    out.append(('lost-' + me, mk(panic=True), None))
                elif m == 'noreread':
                    out.append(('lost-' + me, mk(panic=True),
                                'P2: panic on a late completion'))
                else:
                    # claim; dev_cmd.complete stays published
                    nout = st['outst'] if m == 'noclaim' else None
                    out.append(('late-claim-' + me, mk(outst=nout, **{pk: ('late', rid)}), None))
            else:
                if m == 'earlyreturn':
                    ns, v = ret(me, rid, {'dcc': None})
                    out.append(('return-unclaimed-' + me, ns, v))
                else:
                    out.append(('rewait-' + me, mk(**{pk: ('wait', rid)}), None))
        elif kind == 'late':
            # ufshcd_compl_one_cqe() outside the lock, then wait again
            ns, v = signal(rid, {pk: ('wait', rid)})
            out.append(('late-signal-' + me, ns, v))
        elif kind == 'lateread':
            # split mutant: claim after an unlocked decision
            ns, v = signal(rid, {'outst': None, pk: ('wait', rid)})
            out.append(('late-signal-' + me, ns, v))
    # controller
    if st['db'] is not None and st['hce']:
        out.append(('ctrl-complete', mk(db=None), None))
    # completers
    for c in ('irq', 'poll'):
        if st[c] is None and st['outst'] is not None and st['db'] is None:
            out.append((c + '-claim', mk(**{c: st['outst'], 'outst': None}), None))
        if st[c] is not None:
            ns, v = signal(st[c], {c: None})
            out.append((c + '-signal', ns, v))
    # LU reset of LUN 0
    if not st['lurun'] and st['lu'] is None and st['outst'] is not None:
        out.append(('lu-claim', mk(lu=('cl', st['outst']), outst=None, lurun=True), None))
    if st['lu'] is not None:
        k, rid = st['lu']
        if k == 'cl':
            if st['db'] == rid:
                out.append(('lu-clear-ok', mk(db=None, lu=('ok', rid)), None))
                out.append(('lu-clear-fail', mk(lu=('fail', rid)), None))
            else:
                out.append(('lu-clear-ok', mk(lu=('ok', rid)), None))
        elif k == 'ok':
            ns, v = signal(rid, {'lu': None})
            out.append(('lu-signal', ns, v))
        elif k == 'fail':
            if st['db'] == rid:
                out.append(('lu-reinsert', mk(outst=rid, lu=None), None))
            else:
                ns, v = signal(rid, {'lu': None})
                out.append(('lu-signal', ns, v))
    # ufshcd_hba_stop(), split; competing re-enable
    if st['stop'] is None:
        out.append(('stop-write', mk(hce=0, db=None, stop='written'), None))
        out.append(('stop-write-stuck', mk(stop='written'), None))
    if st['stop'] == 'written':
        if m == 'stalestop' and st['hce'] and st['db'] is not None:
            # the round-4 check: observes HCE=1 (maybe a newer run), panics
            owner = None
            for me in ('a', 'b'):
                ph = st['p' + me]
                if isinstance(ph, tuple) and ph[1] == st['db']:
                    owner = ph
            just = owner is not None and owner[0] == 'clearfail'
            out.append(('stop-observe-panic', mk(panic=True, stop='done'),
                        None if just else 'P2: panic on a request whose own clear did not fail'))
        out.append(('stop-observe', mk(stop='done'), None))
    if st['stop'] in ('written', 'done') and not st['hce']:
        out.append(('re-enable', mk(hce=1), None))
    return [(l, ns, v) for (l, ns, v) in out if ns != s]


def final(s):
    st = dict(zip(FIELDS, s))
    return st['panic'] or (st['pa'] == 'idle' and st['pb'] == 'idle' and
                           st['na'] == K and st['nb'] == K and st['sig'] is None and
                           st['irq'] is None and st['poll'] is None and st['lu'] is None)


def run(m):
    init = (None, 'idle', 'idle', 0, 0, 1, None, None, None, None, None, None, None, False,
            None, False, 0, ())
    seen = {init}
    q = deque([init])
    viol = []
    while q:
        s = q.popleft()
        succ = steps(s, m)
        if not succ and not final(s):
            viol.append(('T: dead end', '-', s))
        for label, ns, v in succ:
            if v:
                viol.append((v, label, s))
            if ns not in seen:
                seen.add(ns)
                q.append(ns)
    return len(seen), viol


INTENDED = {'noreread': 'P2', 'nopanic': 'P4', 'noclaim': 'P3', 'split': 'P3',
            'stalestop': 'P2', 'earlyreturn': 'P7'}


def props(v):
    return sorted({x[0].split(':')[0] for x in v})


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
        hit = [x for x in v if x[0].startswith(prop + ':')]
        ok += bool(hit)
        print('mutant %-12s intended %s %s: %d states, %d violations; properties hit: %s; first %s: %s' %
              (mu, prop, 'HIT' if hit else 'MISSED', n, len(v), ','.join(props(v)) or '-',
               prop, hit[0][0] if hit else '-'))
    print('ufs-devcmd-failstop-model mutants: %d/%d hit their intended property' %
          (ok, len(INTENDED)))
    return 0 if good and ok == len(INTENDED) else 1


if __name__ == '__main__':
    sys.exit(main())
