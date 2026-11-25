#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
Host-side model of the crownlte Wi-Fi radio on/off state machine
(BCM4361 behind the Exynos 9810 PCIe RC, bcmdhd_101_16, sleep-r14 round 11).

Every reachable state is enumerated (breadth-first to a fixpoint, so every
operation sequence of any length is covered) and checked for:

  liveness  From any reachable state, once the hardware works again (REG_ON
            writes and link training succeed), one HAL restart (close swlan0
            and wlan0 if up, then open wlan0) brings Wi-Fi up: wlan0 open,
            bus DATA, RC up, REG_ON high, no link-down mark.
  cfg       DHD never reads endpoint config space while the RC is not up.
  mmio      DHD never touches the BARs while the RC is not up and the bus
            is not marked link-down.
  cut       The RC is never cut under live datapath users (wlan0/swlan0
            traffic, DPC, IRQ) before is_linkdown is published and they
            are stopped.
  inv       Internal invariants (RC up implies REG_ON high; g_wifi_on false
            implies DHD_BUS_DOWN).

The model mirrors the decisions of the real code; each function names the
kernel function it stands for. Not modelled: the sleep reservation and the
owed-off machinery (dhd_pcie_linux.c radio gate; covered by earlier rounds),
dynamic P2P/AP vifs beyond the stale firmware vif, and SDIO.

Mutants re-introduce one HEAD (596e5aff6) decision each; "head" combines
them. Run: python3 wifi_radio_model.py [-v]
"""

import sys
from collections import deque

OFF, PARTIAL, UP = 'off', 'partial', 'up'            # enum exynos_pcie_rc_power
DOWN, DATA, SUSP = 'down', 'data', 'suspend'          # dhd busstate
ERR = -1

FIELDS = (
    'reg_on',     # WLAN_REG_ON high
    'rc',         # RC power (exynos_pcie_rc_power())
    'bus',        # dhd_pub_t.busstate
    'linkdown',   # dhd_bus_t.is_linkdown
    'iface_err',  # iface_op_failed and the other sticky dhd_query_bus_erros() flags
    'force',      # dhd_info_t.wl_accel_force_reg_on (per instance)
    'accel',      # accel state: dhd_info_t.wl_accel_on (HEAD: global g_wifi_accel_on)
    'wifi_on',    # g_wifi_on (global, wl_android.c)
    'up',         # dhd_pub_t.up
    'wlan0',      # wlan0 IFF_UP
    'swlan0',     # swlan0 up with its firmware interface (static IF active)
    'fw_vif',     # firmware interface left behind by a failed IF_DEL
    'hang',       # hang_was_sent
    'hw_fail',    # environment: WLAN_REG_ON low writes fail (transient)
    'train_fail', # environment: RC link training fails (transient)
)

MUTANTS = {
    'off_fails_on_old_error':
        'power-off result includes the teardown error raised by sticky errors '
        '(dhd_net_bus_devreset), and the off clears state only on that result',
    'on_keeps_linkdown':
        'dhd_bus_devreset(FALSE) does not clear is_linkdown at power-on',
    'off_keeps_linkdown':
        'a successful off does not clear is_linkdown',
    'no_rc_check':
        'no RC power check: MASTER readback, probe/remove presence checks and '
        'the devreset teardown run without asking the RC (HEAD)',
    'global_accel':
        'accel state global, owned by accel_on/accel_off, kept across rebind (HEAD)',
    'remove_closes_wlan0_only':
        'PCI remove closes only wlan0 before the MASTER check (HEAD)',
    'cut_before_publish':
        'MASTER fallback cuts the RC before publishing is_linkdown (HEAD)',
}
# Single mutants the fixed design masks with a second, independent layer
# (each is caught together with that layer's mutant, see COMBOS).
EQUIVALENT = {
    'on_keeps_linkdown': 'every on follows an off that cleared is_linkdown',
    'off_keeps_linkdown': 'the next power-on clears is_linkdown',
    'global_accel': 'a confirmed REG_ON low clears the accel state anyway',
    'remove_closes_wlan0_only': 'the fallback cut quiesces the datapath first',
    'cut_before_publish': 'remove closed every DHD netdev before the fallback',
}
COMBOS = {
    'on_and_off_keep_linkdown': ('on_keeps_linkdown', 'off_keeps_linkdown'),
    'remove_hotspot_cut': ('remove_closes_wlan0_only', 'cut_before_publish'),
    'head': ('off_fails_on_old_error', 'no_rc_check', 'global_accel',
             'remove_closes_wlan0_only', 'cut_before_publish'),
}


class Ctx:
    """One run of one operation along one choice sequence."""

    def __init__(self, state, mut, choices):
        self.s = dict(zip(FIELDS, state))
        self.mut = mut
        self.viol = []
        self.choices = choices
        self.pos = 0
        self.arity = []

    def m(self, name):
        return name in self.mut

    def choose(self, n):
        c = self.choices[self.pos] if self.pos < len(self.choices) else 0
        self.arity.append(n)
        self.pos += 1
        return c

    def bad(self, kind, what):
        self.viol.append((kind, what))

    # --- hardware access checks ---------------------------------------
    def cfg_read(self, what):
        if self.s['rc'] != UP:
            self.bad('cfg', '%s with RC %s' % (what, self.s['rc']))

    def mmio(self, what):
        if self.s['rc'] != UP and not self.s['linkdown']:
            self.bad('mmio', '%s with RC %s' % (what, self.s['rc']))

    def errors(self):
        """dhd_query_bus_erros()"""
        return self.s['iface_err'] or self.s['linkdown']

    def state(self):
        return tuple(self.s[f] for f in FIELDS)


def send_hang(c):
    """dhd_os_send_hang_message(): always sets the force flag (WLAN_ACCEL_BOOT);
    latches hang_was_sent and reaches the HAL only while cfg80211 is READY
    (wl_cfg80211_up() .. wl_cfg80211_down(), i.e. while dhd_pub_t.up)."""
    c.s['force'] = True
    if c.s['up']:
        c.s['hang'] = True


# --- PCIe glue (dhd_pcie_linux.c, dhd_pcie.c) ---------------------------

def rc_cut(c, users_live, published):
    """dhdpcie_stop_host_dev() -> exynos_pcie_pm_suspend()"""
    if users_live and not published:
        c.bad('cut', 'RC cut under live datapath, is_linkdown not yet published')
    c.s['rc'] = OFF


def disable_device(c, users_live):
    """dhdpcie_disable_device(): RC check, MASTER readback, fallback cut."""
    s = c.s
    if c.m('no_rc_check'):
        c.cfg_read('MASTER readback')
        if s['rc'] == UP and c.choose(2) == 0:
            return
    else:
        rc = s['rc']
        if rc == UP:
            c.cfg_read('MASTER readback')
            if c.choose(2) == 0:        # readback confirms MASTER clear
                return
        if rc == OFF:                   # nothing reaches the endpoint
            s['linkdown'] = True
            return
    # Fallback: RC up with MASTER not confirmed clear, or link lost.
    if c.m('cut_before_publish'):
        rc_cut(c, users_live, published=False)
        s['linkdown'] = True
    else:
        # dhdpcie_bus_quiesce_for_rc_off(): publish, stop TX/IRQ/DPC, wait busy.
        s['linkdown'] = True
        rc_cut(c, users_live, published=True)


def start_host(c):
    """dhdpcie_start_host_dev() -> exynos_pcie_pm_resume() (ex_poweron_locked)"""
    s = c.s
    if s['train_fail'] or not s['reg_on']:
        s['rc'] = OFF                   # a failed power-on powers the RC off
        return ERR
    s['rc'] = UP
    return 0


def devreset_off(c):
    """dhd_net_bus_devreset(TRUE) -> dhd_bus_devreset(TRUE)"""
    s = c.s
    if not c.m('no_rc_check') and s['rc'] != UP:
        s['linkdown'] = True            # idempotent off: teardown off the BARs
    if s['bus'] != DOWN:
        c.mmio('dhd_bus_stop/intr disable/release')
        disable_device(c, users_live=False)   # datapath stopped by advertise_bus_cleanup
        rc_cut(c, False, True)          # dhdpcie_bus_stop_host_dev()
        s['bus'] = DOWN
    else:
        disable_device(c, users_live=False)
        rc_cut(c, False, True)
    ret = ERR if c.errors() else 0      # wrapper: "retrun error due to query errors"
    s['iface_err'] = False              # wrapper clears the recovery flags (flag TRUE)
    return ret


def devreset_on(c):
    """dhd_net_bus_devreset(FALSE) -> dhd_bus_devreset(FALSE)"""
    s = c.s
    if s['bus'] == DOWN:
        if start_host(c):
            ret = ERR
        else:
            if not c.m('on_keeps_linkdown'):
                s['linkdown'] = False   # "bus->is_linkdown = 0" after RC on
            if s['linkdown']:
                ret = ERR               # enable_device/dongle attach skip a down link
            else:
                c.cfg_read('dhdpcie_bus_enable_device')
                c.mmio('dongle attach / firmware download')
                s['bus'] = DATA
                ret = 0
    else:
        ret = 0                         # "what should we do here"
    if ret == 0 and c.errors():
        ret = ERR
    return ret


def bus_resume(c):
    """dhd_net_bus_resume() -> dhdpcie_bus_suspend(bus, FALSE)"""
    s = c.s
    if s['bus'] not in (DATA, SUSP):
        return ERR                      # "not in a readystate"
    if s['bus'] == DATA:
        return 0
    if start_host(c) == 0:
        c.cfg_read('dhdpcie_resume_dev')
        s['bus'] = DATA
        return 0
    # dhdpcie_resume_failed()
    s['linkdown'] = True
    if c.m('no_rc_check') or s['rc'] == UP:
        c.cfg_read('resume failure MASTER clear')
    send_hang(c)
    return ERR


def bus_suspend(c):
    """dhd_net_bus_suspend() -> dhdpcie_bus_suspend(bus, TRUE), legacy (RC off)"""
    s = c.s
    if c.errors() or s['bus'] not in (DATA, SUSP):
        return ERR
    if s['bus'] == SUSP:
        return 0
    c.mmio('D3 inform')
    c.cfg_read('dhdpcie_suspend_dev')
    s['bus'] = SUSP
    rc_cut(c, False, True)              # dhdpcie_suspend_host_dev()
    return 0


# --- radio on/off (wl_android.c) -----------------------------------------

def set_power_low(c):
    """dhd_net_wifi_platform_set_power(FALSE) -> dhd_wlan_power(0)"""
    if c.s['hw_fail']:
        return ERR
    c.s['reg_on'] = False
    c.s['fw_vif'] = False               # chip off: firmware interfaces gone
    return 0


def off_done(c, ok):
    """dhd_net_radio_off_done()"""
    s = c.s
    if ok and s['bus'] != DOWN:
        ok = False
    if not ok:
        s['force'] = True
        if not c.m('global_accel'):
            s['accel'] = True
        return
    s['iface_err'] = False
    if not c.m('off_keeps_linkdown'):
        s['linkdown'] = False
    s['force'] = False
    if not c.m('global_accel'):
        s['accel'] = False


def power_off(c, force_off):
    """wl_android_wifi_power_off()"""
    s = c.s
    ret = 0
    if s['wifi_on'] or force_off:
        dret = devreset_off(c)
        err = set_power_low(c)
        if c.m('off_fails_on_old_error'):
            ret = dret or err
            off_done(c, ret == 0)
        else:
            ret = err                   # only the REG_ON write decides
            off_done(c, err == 0)
        s['wifi_on'] = False
    return ret


def power_on(c):
    """wl_android_wifi_power_on(): POWERUP_MAX_RETRY attempts. The hardware
    flags are fixed within one call, so two attempts cover the retry path."""
    s = c.s
    if s['wifi_on']:
        return 0
    for _ in range(2):
        s['reg_on'] = True              # set_power(TRUE), result ignored
        if devreset_on(c) == 0:
            s['wifi_on'] = True
            return 0
        devreset_off(c)                 # retry cleanup, results ignored
        set_power_low(c)
    return ERR


def accel_on(c, force):
    """wl_android_wifi_accel_on()"""
    s = c.s
    if force or not s['wifi_on']:
        if s['accel']:
            bus_resume(c)               # "First resume the bus", result logged
            r = power_off(c, True)
            if r:
                return r                # REG_ON not low: refuse, accel stays
        r = power_on(c)
        s['accel'] = True
        return r
    return bus_resume(c)


def accel_off(c, force):
    """wl_android_wifi_accel_off()"""
    if force:
        r = power_off(c, True)
        if c.m('global_accel') and r == 0:
            c.s['accel'] = False
        return r
    return bus_suspend(c)


# --- netdev ops (dhd_linux.c) --------------------------------------------

def dhd_stop_primary(c):
    """dhd_stop() -> __dhd_stop() on the primary"""
    s = c.s
    if s['up']:
        if c.errors() and not s['force']:
            s['force'] = True           # "set force reg on"
        if s['swlan0']:
            return                      # static IF operational: skip chip reset
        s['up'] = False                 # wl_cfg80211_down(), dhd->pub.up = 0
    accel_off(c, s['force'])            # exit: also reached with up == 0
    s['hang'] = False


def dhd_open_primary(c):
    """dhd_open() -> __dhd_open()"""
    s = c.s
    if s['hang']:                       # PREVENT_REOPEN_DURING_HANG
        if s['up']:
            dhd_stop_primary(c)
        else:
            return ERR
    if s['up']:
        return 0
    if c.errors() and not s['force']:
        s['force'] = True
    s['iface_err'] = False              # sticky flags cleared before Wi-Fi on
    s['hang'] = False
    r = accel_on(c, s['force'])
    s['force'] = bool(r)
    if r or s['bus'] != DATA:
        return ERR
    s['up'] = True
    return 0


def op_open_wlan0(c):
    if not c.s['wlan0'] and dhd_open_primary(c) == 0:
        c.s['wlan0'] = True


def op_close_wlan0(c):
    if c.s['wlan0']:
        c.s['wlan0'] = False
        dhd_stop_primary(c)


def if_add(c):
    """_wl_cfg80211_add_if() failure path: IF_ADD collides with a stale vif."""
    s = c.s
    if s['fw_vif']:
        s['iface_err'] = True           # iface_op_failed
        send_hang(c)                    # HANG_REASON_IFACE_ADD_FAILURE
        return ERR
    return 0


def op_open_swlan0(c):
    """dhd_static_if_open(): opens the primary, then the static interface."""
    s = c.s
    if s['swlan0'] or dhd_open_primary(c):
        return
    if if_add(c) == 0:
        s['swlan0'] = True


def op_close_swlan0(c):
    """__dhd_static_if_stop()"""
    s = c.s
    if not s['swlan0']:
        return
    s['swlan0'] = False                 # wl_cfg80211_static_if_close()
    if not s['up']:
        return
    if not s['wlan0']:
        dhd_stop_primary(c)


def op_p2p_add(c):
    """Any other interface creation (P2P/AP vif) while Wi-Fi is up."""
    if c.s['up'] and c.s['bus'] == DATA:
        if_add(c)


def op_if_del_fail_sleep(c):
    """_wl_cfg80211_del_if() failing while system sleep held the bus:
    no HANG, force flag, firmware vif left behind."""
    s = c.s
    if s['up'] and s['bus'] == DATA:
        s['force'] = True
        s['fw_vif'] = True


def op_failed_retrain(c):
    """System sleep whose resume fails: RC power-on failed (RC off), or the
    endpoint restore failed with the RC up. dhdpcie_resume_failed()."""
    s = c.s
    if not (s['bus'] == DATA and s['rc'] == UP):
        return
    if c.choose(2) == 0:
        s['rc'] = OFF
    s['linkdown'] = True
    if c.m('no_rc_check') or s['rc'] == UP:
        c.cfg_read('resume failure MASTER clear')
    send_hang(c)                        # HANG_REASON_PCIE_RC_LINK_UP_FAIL


def op_link_down(c):
    """Link-down IRQ -> ex_linkdown_work() -> DHD link-down callback."""
    s = c.s
    if s['bus'] == DATA and s['rc'] == UP:
        s['rc'] = PARTIAL
        s['linkdown'] = True
        send_hang(c)


def op_hw_fail(c):
    c.s['hw_fail'] = not c.s['hw_fail']


def op_train_fail(c):
    c.s['train_fail'] = not c.s['train_fail']


def remove(c):
    """dhdpcie_pci_remove() -> dhdpcie_remove_quiesce(), dhd_detach()"""
    s = c.s
    if not c.m('remove_closes_wlan0_only'):
        op_close_swlan0(c)              # every DHD netdev before wlan0
    op_close_wlan0(c)                   # dhd_radio_close_for_remove()
    users_live = s['bus'] == DATA and (s['swlan0'] or s['wlan0'] or s['up'])
    disable_device(c, users_live)
    if c.m('no_rc_check'):
        c.cfg_read('remove presence check')
    if s['bus'] != DOWN:
        c.mmio('dhd_detach teardown')
    op_close_swlan0(c)                  # unregister_netdev() closes what is left


def probe(c):
    """dhdpcie_init() + dhd_register_if() registration Wi-Fi off"""
    s = c.s
    s.update(force=False, linkdown=False, iface_err=False, bus=DOWN, up=False,
             wlan0=False, swlan0=False, hang=False)
    if not c.m('global_accel'):
        s['accel'] = False              # per instance
    if c.m('no_rc_check'):
        c.cfg_read('probe presence check')
    if not (s['rc'] == UP and s['reg_on']):     # dhdpcie_config_reachable()
        s['reg_on'] = True              # wifi_platform_set_power(TRUE)
        start_host(c)                   # wifi_platform_bus_enumerate(TRUE)
    power_off(c, True)                  # wl_android_wifi_off(net, TRUE)
    s['force'] = True


def op_unbind_rebind(c):
    """Debug unbind/bind. A rebind needs the link to probe at all."""
    if c.s['train_fail']:
        return
    remove(c)
    probe(c)


def op_hal_restart(c):
    """HANG -> Wi-Fi HAL restart: all interfaces off, then wlan0 on."""
    op_close_swlan0(c)
    op_close_wlan0(c)
    op_open_wlan0(c)


OPS = [
    ('open', op_open_wlan0),
    ('close', op_close_wlan0),
    ('hotspot_on', op_open_swlan0),
    ('hotspot_off', op_close_swlan0),
    ('if_add', op_p2p_add),
    ('if_del_fail_sleep', op_if_del_fail_sleep),
    ('failed_retrain', op_failed_retrain),
    ('link_down', op_link_down),
    ('reg_on_fail_toggle', op_hw_fail),
    ('train_fail_toggle', op_train_fail),
    ('unbind_rebind', op_unbind_rebind),
    ('hal_restart', op_hal_restart),
]


def run_all(state, fn, mut):
    """All outcomes of fn on state over its internal choices."""
    out = []
    stack = [()]
    while stack:
        prefix = stack.pop()
        c = Ctx(state, mut, prefix)
        fn(c)
        out.append((c.state(), c.viol))
        for i in range(len(prefix), len(c.arity)):
            base = list(prefix) + [0] * (i - len(prefix))
            for alt in range(1, c.arity[i]):
                stack.append(tuple(base + [alt]))
    return out


def invariants(st):
    s = dict(zip(FIELDS, st))
    v = []
    if s['rc'] == UP and not s['reg_on']:
        v.append(('inv', 'RC up with REG_ON low'))
    if not s['wifi_on'] and s['bus'] != DOWN:
        v.append(('inv', 'g_wifi_on false with bus %s' % s['bus']))
    return v


def wifi_up(st):
    s = dict(zip(FIELDS, st))
    return (s['wlan0'] and s['up'] and s['bus'] == DATA and s['rc'] == UP and
            s['reg_on'] and not s['linkdown'])


def initial(mut):
    base = dict(reg_on=True, rc=UP, bus=DOWN, linkdown=False, iface_err=False,
                force=False, accel=False, wifi_on=True, up=False, wlan0=False,
                swlan0=False, fw_vif=False, hang=False, hw_fail=False,
                train_fail=False)
    st = tuple(base[f] for f in FIELDS)
    # Boot: the platform probe powered the radio and trained the link; the
    # registration off finds MASTER clear (first choice).
    c = Ctx(st, mut, ())
    probe(c)
    assert not c.viol
    return c.state()


def trace(parent, st):
    path = []
    while parent[st] is not None:
        prev, op = parent[st]
        path.append(op)
        st = prev
    return list(reversed(path))


def check(mut, verbose=False):
    st0 = initial(mut)
    parent = {st0: None}
    depth = {st0: 0}
    q = deque([st0])
    transitions = 0
    found = {}

    def note(kind, what, st, extra):
        if kind not in found:
            found[kind] = (what, trace(parent, st) + extra)

    while q:
        st = q.popleft()
        for v in invariants(st):
            note(v[0], v[1], st, [])
        for name, fn in OPS:
            for nst, viol in run_all(st, fn, mut):
                transitions += 1
                for kind, what in viol:
                    note(kind, what, st, [name])
                if nst not in parent:
                    parent[nst] = (st, name)
                    depth[nst] = depth[st] + 1
                    q.append(nst)

    # Liveness: hardware works again, then one HAL restart.
    live_fail = 0
    for st in parent:
        s = dict(zip(FIELDS, st))
        s.update(hw_fail=False, train_fail=False)
        healed = tuple(s[f] for f in FIELDS)
        for nst, viol in run_all(healed, op_hal_restart, mut):
            if viol or not wifi_up(nst):
                live_fail += 1
                note('liveness', 'HAL restart leaves Wi-Fi %s' %
                     ('with ' + viol[0][1] if viol else 'down: %s' %
                      dict(zip(FIELDS, nst))), st, ['heal', 'hal_restart'])

    # Operation sequences of each length (paths in the transition graph).
    paths, layer = 0, {st0: 1}
    maxd = max(depth.values())
    for _ in range(maxd):
        nxt = {}
        for st, n in layer.items():
            for _, fn in OPS:
                for nst, _ in run_all(st, fn, mut):
                    nxt[nst] = nxt.get(nst, 0) + n
        paths += sum(nxt.values())
        layer = nxt
    return dict(states=len(parent), transitions=transitions, depth=maxd,
                paths=paths, live_fail=live_fail, found=found)


# Review R11 traces: (op, choices) steps; choice 1 in disable_device = the
# MASTER readback does not confirm the bit clear.
SCENARIOS = {
    'R11-1 IF_DEL in sleep, IF_ADD collision, HAL restart':
        [('open', ()), ('if_del_fail_sleep', ()), ('if_add', ()),
         ('hal_restart', ())],
    'R11-1 failed retrain, HAL restart':
        [('open', ()), ('failed_retrain', ()), ('hal_restart', ())],
    'R11-3 hotspot up, unbind with MASTER stuck, rebind, open':
        [('hotspot_on', ()), ('unbind_rebind', (1,)), ('hal_restart', ())],
    'R11-4 accelerated off, unbind/rebind, open':
        [('open', ()), ('close', ()), ('unbind_rebind', ()), ('open', ())],
}


def scenario(steps, mut):
    st = initial(mut)
    ops = dict(OPS)
    viol = []
    for name, choices in steps:
        c = Ctx(st, mut, choices)
        ops[name](c)
        viol += c.viol
        st = c.state()
    # A second HAL restart shows whether the failure is a loop.
    c = Ctx(st, mut, ())
    op_hal_restart(c)
    return wifi_up(st) and not viol, viol, wifi_up(c.state())


def main():
    verbose = '-v' in sys.argv
    rc = 0
    for title, steps in SCENARIOS.items():
        res = []
        for name, mut in (('fixed', ()), ('head', COMBOS['head'])):
            ok, viol, again = scenario(steps, set(mut))
            if ok:
                res.append(name + ' up')
            else:
                res.append('%s FAILS: %s; %s' % (
                    name, viol[0][1] if viol else 'Wi-Fi down',
                    'next restart up' if again else 'still down after another restart'))
            if name == 'fixed' and not ok:
                rc = 1
        print('scenario %s\n    %s' % (title, '; '.join(res)))
    runs = [('fixed', ())] + [(k, (k,)) for k in MUTANTS] + \
           [(k, v) for k, v in COMBOS.items()]
    for name, mut in runs:
        r = check(set(mut), verbose)
        kinds = sorted(r['found'])
        if not kinds and name in EQUIVALENT:
            verdict = 'equivalent: ' + EQUIVALENT[name]
        elif not kinds:
            verdict = 'PASS'
        else:
            verdict = 'CAUGHT: ' + ','.join(kinds)
        print('%-25s states %4d  transitions %5d  depth %d  sequences %9d  %s' %
              (name, r['states'], r['transitions'], r['depth'], r['paths'], verdict))
        # The fixed model passes, EQUIVALENT mutants pass, every other is caught.
        if bool(kinds) != (name != 'fixed' and name not in EQUIVALENT):
            rc = 1
            print('    UNEXPECTED')
        if kinds and (verbose or name == 'fixed'):
            for k in kinds:
                what, path = r['found'][k]
                print('    %s: %s\n      trace: %s' % (k, what, ' -> '.join(path)))
    return rc


if __name__ == '__main__':
    sys.exit(main())
