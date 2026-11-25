#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
Host-side model of the crownlte Wi-Fi radio on/off state machine
(BCM4361 behind the Exynos 9810 PCIe RC, bcmdhd_101_16, sleep-r14 round 12).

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
            are stopped, nor after a drain of the bus busy contexts timed
            out (publishing does not finish a context already past its check).
  cto       A CTO recovery queued in one radio power session never runs in
            a later one.
  enable    An open (wlan0 or swlan0) that collides with system sleep ends
            in the same state as the same open made after the resume.
  inv       Internal invariants (RC up implies REG_ON high; g_wifi_on false
            implies DHD_BUS_DOWN).

A second, separate check (LOCK_PATHS) builds the wait-for graph of RTNL,
dhd_net_if_mutex, the wiphy lock and the DHD deferred work (a flush or
cancel_work_sync() waits for it like a lock) over the paths that take them,
and requires it free of cycles not serialized by a common outer lock.

The model mirrors the decisions of the real code; each function names the
kernel function it stands for. Not modelled: the sleep reservation and the
owed-off machinery (dhd_pcie_linux.c radio gate; covered by earlier rounds)
except an open colliding with it, dynamic P2P/AP vifs beyond the stale
firmware vif, and SDIO.

Mutants re-introduce one HEAD (596e5aff6 for round 11, 7324f8757 for round
12) decision each; "head" and "head12" combine them.
Run: python3 wifi_radio_model.py [-v]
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
    'blocked',    # dhd_bus_t.rc_cut_blocked: a busy context outlived a drain
    'bound',      # DHD bound to the endpoint (a failed probe leaves it unbound)
    'saved_bad',  # pci_dev saved header all-ones (PCI core PM while unbound)
    'cto_en',     # dhd_bus_t.cto_enable (reset by every dongle attach)
    'cto_work',   # queued CTO recovery: None, 'cur' (this power session), 'stale'
)

NOWORK, CUR, STALE = None, 'cur', 'stale'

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
    # Round 12 (7324f8757 decisions).
    'cut_after_failed_drain':
        'the MASTER fallback cuts the RC although the drain timed out (R12-3)',
    'stop_host_ignores_block':
        'the fallback keeps the RC on after a timed-out drain, but the RC off '
        'later in the same Wi-Fi off (dhdpcie_stop_host_dev()) still cuts it',
    'bar_check_saved_header':
        'rebind verifies the reprogrammed BARs against the saved header, which '
        'PCI core PM overwrote with all-ones while unbound (R12-1)',
    'cto_runtime_enable':
        'the cto_prevention IOVAR enables CTO at runtime; its recovery work '
        'is not ordered against power cycles (R12-4)',
    'no_open_retry':
        'an open that collides with system sleep returns -EBUSY and nothing '
        'redoes it (R12-5)',
    'failed_retrain_keeps_data':
        'model gap of round 11: a failed retrain leaves the bus in DATA '
        '(the code leaves DHD_BUS_SUSPEND); not a code mutant',
}
# Single mutants the fixed design masks with a second, independent layer
# (each is caught together with that layer's mutant, see COMBOS).
EQUIVALENT = {
    'on_keeps_linkdown': 'every on follows an off that cleared is_linkdown',
    'off_keeps_linkdown': 'the next power-on clears is_linkdown',
    'global_accel': 'a confirmed REG_ON low clears the accel state anyway',
    'remove_closes_wlan0_only': 'the fallback cut quiesces the datapath first',
    'cut_before_publish': 'remove closed every DHD netdev before the fallback',
    'failed_retrain_keeps_data': 'the off handles SUSPEND and DATA alike',
}
COMBOS = {
    'on_and_off_keep_linkdown': ('on_keeps_linkdown', 'off_keeps_linkdown'),
    'remove_hotspot_cut': ('remove_closes_wlan0_only', 'cut_before_publish'),
    'head': ('off_fails_on_old_error', 'no_rc_check', 'global_accel',
             'remove_closes_wlan0_only', 'cut_before_publish'),
    'head12': ('cut_after_failed_drain', 'bar_check_saved_header',
               'cto_runtime_enable', 'no_open_retry'),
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
    """exynos_pcie_pm_suspend(), the RC power-off itself"""
    if users_live and not published:
        c.bad('cut', 'RC cut under live datapath, is_linkdown not yet published')
    if c.s['blocked']:
        c.bad('cut', 'RC cut while a busy context outlived the drain')
    c.s['rc'] = OFF


def stop_host(c):
    """dhdpcie_stop_host_dev(): no cut while rc_cut_blocked"""
    if c.s['blocked'] and not c.m('stop_host_ignores_block'):
        return
    rc_cut(c, False, True)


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
        return
    # dhdpcie_bus_quiesce_for_rc_off(): publish, stop TX, drain busy contexts.
    s['linkdown'] = True
    if c.choose(2) == 1:                # the drain timed out
        if c.m('cut_after_failed_drain'):
            s['blocked'] = True         # the context is still there
            rc_cut(c, users_live, published=True)
            s['blocked'] = False        # (HEAD has no such flag)
            return
        s['blocked'] = True             # RC kept on, logged
        return
    s['blocked'] = False                # the bus is idle now
    rc_cut(c, users_live, published=True)   # IRQ and DPC stopped, then cut


def start_host(c):
    """dhdpcie_start_host_dev() -> exynos_pcie_pm_resume() (ex_poweron_locked):
    clears rc_cut_blocked; a link found lost is power-cycled first."""
    s = c.s
    s['blocked'] = False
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
        stop_host(c)                    # dhdpcie_bus_stop_host_dev()
        s['bus'] = DOWN
    else:
        disable_device(c, users_live=False)
        stop_host(c)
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
                s['cto_en'] = False     # dhdpcie_dongle_attach(): CTO off here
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
    stop_host(c)                        # dhdpcie_suspend_host_dev()
    return 0


# --- radio on/off (wl_android.c) -----------------------------------------

def set_power_low(c):
    """dhd_net_wifi_platform_set_power(FALSE) -> dhd_wlan_power(0)"""
    s = c.s
    if s['hw_fail']:
        return ERR
    s['reg_on'] = False
    s['fw_vif'] = False                 # chip off: firmware interfaces gone
    if s['rc'] == UP:
        s['rc'] = PARTIAL               # an RC kept on loses the link
    if s['cto_work'] == CUR:
        s['cto_work'] = STALE           # this power session has ended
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
    if not c.m('failed_retrain_keeps_data'):
        s['bus'] = SUSP                 # dhdpcie_bus_suspend(FALSE) returns early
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
    """dhdpcie_init() + dhd_register_if() registration Wi-Fi off. A new bus
    instance: no rc_cut_blocked, CTO off, deferred work (and any queued CTO
    recovery) new."""
    s = c.s
    s.update(force=False, linkdown=False, iface_err=False, bus=DOWN, up=False,
             wlan0=False, swlan0=False, hang=False, blocked=False,
             cto_en=False, cto_work=NOWORK)
    if not c.m('global_accel'):
        s['accel'] = False              # per instance
    if c.m('no_rc_check'):
        c.cfg_read('probe presence check')
    if not (s['rc'] == UP and s['reg_on']):     # dhdpcie_config_reachable()
        s['reg_on'] = True              # wifi_platform_set_power(TRUE)
        start_host(c)                   # wifi_platform_bus_enumerate(TRUE)
        # BARs reprogrammed from the assigned resources, then verified.
        if c.m('bar_check_saved_header') and s['saved_bad']:
            # Verified against the all-ones saved header: probe fails, and
            # its error path powers everything off. Nothing is bound.
            rc_cut(c, False, True)      # wifi_platform_bus_enumerate(FALSE)
            s['reg_on'] = False         # wifi_platform_set_power(FALSE)
            s['bound'] = False
            return
    s['bound'] = True
    s['saved_bad'] = False              # pci_save_state() with the link up
    power_off(c, True)                  # wl_android_wifi_off(net, TRUE)
    s['force'] = True


def pci_core_sleep_unbound(c):
    """pci_pm_suspend_noirq() of the unbound endpoint: pci_save_state(); the
    RC refuses the reads unless it is up, and all-ones is saved. The resume's
    pci_restore_state() writes are refused the same way (no DHD access)."""
    c.s['saved_bad'] = c.s['rc'] != UP


def op_unbind_rebind(c):
    """Debug unbind/bind (or just bind, after a failed probe). A rebind needs
    the link to probe at all."""
    if c.s['train_fail']:
        return
    if c.s['bound']:
        remove(c)
    probe(c)


def op_unbind_sleep_rebind(c):
    """Unbind, system sleep while unbound (PCI core PM), bind."""
    if c.s['train_fail']:
        return
    if c.s['bound']:
        remove(c)
    pci_core_sleep_unbound(c)
    probe(c)


def op_hal_restart(c):
    """HANG -> Wi-Fi HAL restart: all interfaces off, then wlan0 on."""
    op_close_swlan0(c)
    op_close_wlan0(c)
    op_open_wlan0(c)


def op_recover(c):
    """Liveness: bind if unbound, then one HAL restart."""
    if not c.s['bound']:
        op_unbind_rebind(c)
    op_hal_restart(c)


# --- CTO (dhd_pcie.c IOV_CTO_PREVENTION, dhdpcie_bus_isr, deferred work) -----

def op_cto_enable(c):
    """cto_prevention IOVAR: refused on Exynos9810 (fixed)."""
    s = c.s
    if s['up'] and s['bus'] == DATA and c.m('cto_runtime_enable'):
        s['cto_en'] = True              # dhdpcie_cto_init(bus, TRUE)


def op_cto_irq(c):
    """dhdpcie_bus_isr() CTO bit -> dhd_schedule_cto_recovery() (needs up)."""
    s = c.s
    if s['cto_en'] and s['up'] and s['bus'] == DATA and s['rc'] == UP:
        s['cto_work'] = CUR


def op_cto_work(c):
    """dhd_cto_recovery_handler() runs, at any time after it was queued."""
    s = c.s
    work, s['cto_work'] = s['cto_work'], NOWORK
    if work is NOWORK or not s['up'] or s['linkdown']:
        return
    if work == STALE:
        c.bad('cto', 'CTO recovery queued before a power cycle resets the new session')
    c.cfg_read('dhdpcie_cto_error_recovery')


# --- opens colliding with system sleep (dhd_open_gated(), radio_close_work) ---

def op_open_in_sleep(c):
    """wlan0 ndo_open while system sleep holds the radio: -EBUSY; the open is
    owed and the work opens wlan0 once the sleep (a successful round trip)
    has ended, unless it came up meanwhile."""
    if c.s['wlan0'] or c.m('no_open_retry'):
        return
    op_open_wlan0(c)                    # dev_open() from dhd_radio_close_work()


def op_hotspot_in_sleep(c):
    """The same for swlan0 (dhd_static_if_open())."""
    if c.s['swlan0'] or c.m('no_open_retry'):
        return
    op_open_swlan0(c)


def bound_only(fn):
    def op(c):
        if c.s['bound']:
            fn(c)
    return op


OPS = [
    ('open', bound_only(op_open_wlan0)),
    ('close', bound_only(op_close_wlan0)),
    ('hotspot_on', bound_only(op_open_swlan0)),
    ('hotspot_off', bound_only(op_close_swlan0)),
    ('if_add', bound_only(op_p2p_add)),
    ('if_del_fail_sleep', bound_only(op_if_del_fail_sleep)),
    ('failed_retrain', bound_only(op_failed_retrain)),
    ('link_down', bound_only(op_link_down)),
    ('reg_on_fail_toggle', op_hw_fail),
    ('train_fail_toggle', op_train_fail),
    ('unbind_rebind', op_unbind_rebind),
    ('unbind_sleep_rebind', op_unbind_sleep_rebind),
    ('hal_restart', bound_only(op_hal_restart)),
    ('cto_enable', bound_only(op_cto_enable)),
    ('cto_irq', bound_only(op_cto_irq)),
    ('cto_work', bound_only(op_cto_work)),
    ('open_in_sleep', bound_only(op_open_in_sleep)),
    ('hotspot_in_sleep', bound_only(op_hotspot_in_sleep)),
]
# The 'enable' property: each colliding open against the plain open.
ENABLE_PAIRS = [('open_in_sleep', 'open'), ('hotspot_in_sleep', 'hotspot_on')]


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
                train_fail=False, blocked=False, bound=True, saved_bad=False,
                cto_en=False, cto_work=NOWORK)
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
        results = {}
        for name, fn in OPS:
            results[name] = run_all(st, fn, mut)
            for nst, viol in results[name]:
                transitions += 1
                for kind, what in viol:
                    note(kind, what, st, [name])
                if nst not in parent:
                    parent[nst] = (st, name)
                    depth[nst] = depth[st] + 1
                    q.append(nst)
        # enable: an open that collided with sleep ends like a plain open.
        for slept, plain in ENABLE_PAIRS:
            a = {nst for nst, _ in results[slept]}
            b = {nst for nst, _ in results[plain]}
            if a != b:
                note('enable', '%s does not end like %s' % (slept, plain), st, [slept])

    # Liveness: hardware works again, then (bind if unbound and) one HAL restart.
    live_fail = 0
    for st in parent:
        s = dict(zip(FIELDS, st))
        s.update(hw_fail=False, train_fail=False)
        healed = tuple(s[f] for f in FIELDS)
        for nst, viol in run_all(healed, op_recover, mut):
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


# Review traces: (op, choices) steps, and the HEAD combination they break.
# In disable_device: choice 1 at the MASTER readback = not confirmed clear;
# at the fallback = the drain timed out.
SCENARIOS = {
    'R11-1 IF_DEL in sleep, IF_ADD collision, HAL restart':
        ([('open', ()), ('if_del_fail_sleep', ()), ('if_add', ()),
          ('hal_restart', ())], 'head'),
    'R11-1 failed retrain, HAL restart':
        ([('open', ()), ('failed_retrain', ()), ('hal_restart', ())], 'head'),
    'R11-3 hotspot up, unbind with MASTER stuck, rebind, open':
        ([('hotspot_on', ()), ('unbind_rebind', (1,)), ('hal_restart', ())], 'head'),
    'R11-4 accelerated off, unbind/rebind, open':
        ([('open', ()), ('close', ()), ('unbind_rebind', ()), ('open', ())], 'head'),
    'R12-1 Wi-Fi off, unbind, system sleep, rebind, open':
        ([('open', ()), ('close', ()), ('unbind_sleep_rebind', ()),
          ('hal_restart', ())], 'head12'),
    'R12-3 link lost, HAL restart whose drain times out':
        ([('open', ()), ('link_down', ()), ('hal_restart', (1,))], 'head12'),
    'R12-4 CTO on at runtime, CTO, forced off, on, recovery runs':
        ([('open', ()), ('cto_enable', ()), ('cto_irq', ()),
          ('if_del_fail_sleep', ()), ('close', ()), ('open', ()),
          ('cto_work', ())], 'head12'),
    'R12-5 Wi-Fi on collides with system sleep':
        ([('open_in_sleep', ())], 'head12'),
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
    op_recover(c)
    return wifi_up(st) and not viol, viol, wifi_up(c.state())


# --- lock wait-for graph (finding R12-2) ------------------------------------
#
# Each path is a list of steps: ('lock', L) blocks until L is free, ('unlock',
# L), ('wait', L) blocks until whoever holds L releases it without taking it
# (cancel_work_sync()/flush of the deferred work, held by its handler), and
# ('try', L, X) polls L but gives up while L's holder waits for X
# (dhd_deferred_rtnl_lock(): a close holding RTNL waits for the work).
# Locks: rtnl, net_if (dhd_net_if_mutex), wiphy (cfg80211 wiphy mutex, taken
# by the netdev notifier on register/unregister), work (the DHD deferred
# work: held by the running handler).

def lock_paths(mut):
    m = mut.__contains__
    worker_rtnl = ('lock', 'rtnl') if m('worker_blocks_on_rtnl') else ('try', 'rtnl', 'work')
    if m('worker_mutex_before_rtnl'):
        # HEAD: net_if, then register_netdev()/unregister_netdev() take RTNL.
        ifdel = [('lock', 'work'), ('lock', 'net_if'), ('lock', 'rtnl'),
                 ('lock', 'wiphy'), ('unlock', 'wiphy'), ('unlock', 'rtnl'),
                 ('unlock', 'net_if'), ('unlock', 'work')]
    else:
        ifdel = [('lock', 'work'), worker_rtnl, ('lock', 'net_if'),
                 ('lock', 'wiphy'), ('unlock', 'wiphy'), ('unlock', 'net_if'),
                 ('unlock', 'rtnl'), ('unlock', 'work')]
    if m('detach_mutex_before_rtnl'):
        detach = [('lock', 'net_if'), ('lock', 'rtnl'), ('lock', 'wiphy'),
                  ('unlock', 'wiphy'), ('unlock', 'rtnl'), ('unlock', 'net_if')]
    else:
        detach = [('lock', 'rtnl'), ('lock', 'net_if'), ('lock', 'wiphy'),
                  ('unlock', 'wiphy'), ('unlock', 'net_if'), ('unlock', 'rtnl')]
    return {
        # __dhd_stop() of the primary (ndo_stop, the owed close work, remove):
        # removes the vifs under net_if, then waits for the deferred work.
        'close': [('lock', 'rtnl'), ('lock', 'net_if'), ('lock', 'wiphy'),
                  ('unlock', 'wiphy'), ('unlock', 'net_if'), ('wait', 'work'),
                  ('unlock', 'rtnl')],
        'deferred IF_DEL/IF_ADD': ifdel,
        'deferred set_mac/mcast': [('lock', 'work'), ('lock', 'net_if'),
                                   ('unlock', 'net_if'), ('unlock', 'work')],
        # nl80211 del_interface -> P2P discovery delete (wl_cfg80211.c).
        'p2p delete': [('lock', 'rtnl'), ('lock', 'wiphy'), ('lock', 'net_if'),
                       ('unlock', 'net_if'), ('unlock', 'wiphy'), ('unlock', 'rtnl')],
        # Private ioctl / ndo_open: wl_android_wifi_on/off.
        'wifi on/off': [('lock', 'rtnl'), ('lock', 'net_if'), ('unlock', 'net_if'),
                        ('unlock', 'rtnl')],
        'detach vif cleanup': detach,
        'detach deferred deinit': [('wait', 'work')],
        # dhd_radio_close_work(): owed off and deferred opens under RTNL.
        'radio work': [('lock', 'rtnl'), ('lock', 'net_if'), ('unlock', 'net_if'),
                       ('wait', 'work'), ('unlock', 'rtnl')],
    }


def lock_edges(paths):
    """Wait-for edges (held -> wanted), each with the locks held for it, and
    for a 'try' the resource its holder must wait for to make it give up."""
    edges = []
    for name, steps in paths.items():
        held = []
        for st in steps:
            kind, l = st[0], st[1]
            if kind in ('lock', 'wait', 'try'):
                for h in held:
                    edges.append((h, l, frozenset(held), name,
                                  st[2] if kind == 'try' else None))
                if kind != 'wait':
                    held.append(l)
            elif kind == 'unlock':
                held.remove(l)
    return edges


def lock_cycles(mut):
    """Cycles of the wait-for graph that are real deadlocks: no lock held
    across every edge (a common outer lock serializes them), and no 'try'
    edge whose holder waits for the resource that makes it give up."""
    edges = lock_edges(lock_paths(mut))
    bad = []

    def walk(start, node, path, seen):
        for e in edges:
            if e[0] != node:
                continue
            p = path + [e]
            if e[1] == start:
                common = frozenset.intersection(*[x[2] for x in p])
                gives_up = any(
                    x[4] is not None and p[(i + 1) % len(p)][1] == x[4]
                    for i, x in enumerate(p))
                if not common and not gives_up:
                    bad.append(p)
            elif e[1] not in seen and len(p) < 6:
                walk(start, e[1], p, seen | {e[1]})

    for l in {e[0] for e in edges}:
        walk(l, l, [], {l})
    return bad


LOCK_MUTANTS = {
    'worker_mutex_before_rtnl': 'IF_ADD/IF_DEL take net_if, then RTNL (HEAD)',
    'worker_blocks_on_rtnl': 'IF_ADD/IF_DEL block on RTNL (rtnl_lock())',
    'detach_mutex_before_rtnl': 'detach removes vifs under net_if, then RTNL (HEAD)',
}


def main():
    verbose = '-v' in sys.argv
    rc = 0
    for name, mut in [('fixed', ())] + [(k, (k,)) for k in LOCK_MUTANTS] + \
            [('head12', tuple(LOCK_MUTANTS))]:
        cyc = lock_cycles(set(mut))
        if cyc:
            p = cyc[0]
            verdict = 'CAUGHT: deadlock %s' % ' | '.join(
                '%s: holds %s, waits %s' % (e[3], e[0], e[1]) for e in p)
        else:
            verdict = 'PASS'
        print('locks %-24s %s' % (name, verdict))
        if bool(cyc) != (name != 'fixed'):
            rc = 1
            print('    UNEXPECTED')
    for title, (steps, head) in SCENARIOS.items():
        res = []
        for name, mut in (('fixed', ()), (head, COMBOS[head])):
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
