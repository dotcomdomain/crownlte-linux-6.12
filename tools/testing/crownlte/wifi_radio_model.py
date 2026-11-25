#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
Host-side model of the crownlte Wi-Fi radio on/off state machine
(BCM4361 behind the Exynos 9810 PCIe RC, bcmdhd_101_16, sleep-r14 round 13).

Every reachable state is enumerated (breadth-first to a fixpoint, so every
operation sequence of any length is covered) and checked for:

  liveness  From any reachable state, once the hardware works again (REG_ON
            writes and link training succeed, and no bus busy context is
            stuck: every drain completes), one HAL restart (close swlan0
            and wlan0 if up, then open wlan0) brings Wi-Fi up: wlan0 open,
            bus DATA, RC up, REG_ON high, no link-down mark.
  cfg       DHD never reads endpoint config space while the RC is not up.
  mmio      DHD never touches the BARs while the RC is not up and the bus
            is not marked link-down.
  cut       The RC is never cut under live datapath users (wlan0/swlan0
            traffic, DPC, IRQ) before is_linkdown is published and they
            are stopped, nor while a bus busy context outlived a drain
            (publishing does not finish a context already past its check),
            on any cut path: the Wi-Fi off, the power-on cycle of a lost
            link, and system sleep (the RC's suspend_noirq).
  unmap     The BARs are never unmapped while such a context may be inside.
  dma       The DMA rings are never freed while the endpoint may still
            master DMA (MASTER not confirmed clear, link up, RC on, REG_ON
            high).
  cto       A CTO recovery queued in one radio power session never runs in
            a later one.
  enable    An open (wlan0 or swlan0) that meets system sleep wins over it:
            every outcome of the plain open is possible, and the only other
            outcome is a visible failure that changes nothing. No interface
            ever comes up without an open by its user.
  inv       Internal invariants (RC up implies REG_ON high; g_wifi_on false
            implies DHD_BUS_DOWN; rc_cut_blocked implies DHD_BUS_DOWN).

A second, separate check (LOCK_PATHS) builds the wait-for graph of RTNL,
dhd_net_if_mutex, the wiphy lock and the DHD works (a flush or
cancel_work_sync() waits for a work like a lock) over the paths that take
them, and requires it free of cycles not serialized by a common outer lock.
Each rtnl_unlock() after a netdev unregister includes netdev_run_todo(): it
takes RTNL again and waits for the netdev's references, which RTNL holders
may need to drop.

Drains are nondeterministic everywhere (Wi-Fi off, its MASTER fallback, the
power-on and system-sleep redrains, PCI remove): each either completes or
leaves a busy context behind. 'busy' is that truth, 'blocked' what the
driver believes (rc_cut_blocked). PCI remove ends the instance: contexts
that outlive its drain are not modelled past dhd_detach().

The model mirrors the decisions of the real code; each function names the
kernel function it stands for. Not modelled: the sleep reservation and the
owed-off machinery (dhd_pcie_linux.c radio gate; covered by earlier rounds)
except an open meeting it and a system sleep with Wi-Fi off (the healthy
s2idle with Wi-Fi up is unchanged and not modelled), the time an open
waits, dynamic P2P/AP vifs beyond the stale firmware vif, and SDIO.

Mutants re-introduce one HEAD (596e5aff6 for round 11, 7324f8757 for round
12, 162eb5691 for round 13) decision each; "head", "head12" and "head13"
combine them.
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
    'blocked',    # dhd_bus_t.rc_cut_blocked (driver belief, mirrored to the RC)
    'busy',       # truth: a bus busy context outlived the last drain
    'ep_dma',     # endpoint may master DMA (MASTER unconfirmed, link up, RC on)
    'prot_owed',  # dhd_bus_t.prot_reset_owed: an off kept the DMA rings
    'bars_kept',  # dhd_bus_t.bars_kept: an off kept the BARs mapped
    'open_owed',  # round 12 only: an open redone by the radio work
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
    'open_no_abort':
        'an open that meets system sleep waits for it and returns -EBUSY; it '
        'does not abort the sleep (R12-5, R13-2)',
    'failed_retrain_keeps_data':
        'model gap of round 11: a failed retrain leaves the bus in DATA '
        '(the code leaves DHD_BUS_SUSPEND); not a code mutant',
    # Round 13 (162eb5691 decisions).
    'owed_open_retry':
        'an open that gave up on system sleep is owed and redone by the radio '
        'work after the sleep; a DOWN of the down netdev does not cancel it (R13-2)',
    'drain1_ignored':
        'the first drain of the Wi-Fi off does not decide rc_cut_blocked: only '
        'the MASTER fallback\'s drain does (R13-3)',
    'unmap_before_master':
        'the Wi-Fi off unmaps the BARs before the MASTER check, whatever the '
        'drain left (R13-3)',
    'free_rings_dma_live':
        'the Wi-Fi off frees the DMA rings with MASTER unconfirmed, the link '
        'up and the RC kept on, before REG_ON low (R13-3)',
    'poweron_cycles_blocked':
        'a power-on clears rc_cut_blocked and cycles an RC with its link lost '
        'without a redrain (R13-3)',
    'sleep_ignores_block':
        'system sleep with Wi-Fi off skips DHD\'s checks and the RC\'s '
        'suspend_noirq cuts an RC the drain kept on (R13-4)',
    'remove_frees_dma_live':
        'PCI remove frees the DMA rings although the endpoint may still master '
        'DMA (REG_ON low failed)',
}
# Single mutants the fixed design masks with a second, independent layer
# (each is caught together with that layer's mutant, see COMBOS).
EQUIVALENT = {
    'on_keeps_linkdown': 'every on follows an off that cleared is_linkdown',
    'off_keeps_linkdown': 'the next power-on clears is_linkdown',
    'global_accel': 'a confirmed REG_ON low clears the accel state anyway',
    'remove_closes_wlan0_only': 'the fallback cut quiesces the datapath first',
    'failed_retrain_keeps_data': 'the off handles SUSPEND and DATA alike',
}
COMBOS = {
    'on_and_off_keep_linkdown': ('on_keeps_linkdown', 'off_keeps_linkdown'),
    'remove_hotspot_cut': ('remove_closes_wlan0_only', 'cut_before_publish'),
    'head': ('off_fails_on_old_error', 'no_rc_check', 'global_accel',
             'remove_closes_wlan0_only', 'cut_before_publish'),
    'head12': ('cut_after_failed_drain', 'bar_check_saved_header',
               'cto_runtime_enable', 'open_no_abort'),
    'head13': ('open_no_abort', 'owed_open_retry', 'drain1_ignored',
               'unmap_before_master', 'free_rings_dma_live',
               'poweron_cycles_blocked', 'sleep_ignores_block',
               'remove_frees_dma_live'),
}


class Ctx:
    """One run of one operation along one choice sequence."""

    def __init__(self, state, mut, choices, heal=False):
        self.s = dict(zip(FIELDS, state))
        self.heal = heal                # liveness: every drain completes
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

def drain(c, decides=True):
    """dhdpcie_advertise_bus_cleanup() / dhdpcie_bus_redrain(): every bus busy
    context finishes, or one outlives the wait. The result decides
    rc_cut_blocked (dhdpcie_bus_set_cut_blocked(), mirrored to the RC)."""
    s = c.s
    done = True if c.heal else c.choose(2) == 0
    s['busy'] = not done
    if decides:
        s['blocked'] = not done
    return done


def rc_cut(c, users_live, published):
    """ex_poweroff_locked(), the RC power-off itself (PERST resets the endpoint)"""
    if users_live and not published:
        c.bad('cut', 'RC cut under live datapath, is_linkdown not yet published')
    if c.s['busy']:
        c.bad('cut', 'RC cut while a busy context outlived the drain')
    c.s['ep_dma'] = False
    c.s['rc'] = OFF


def unmap(c):
    """dhdpcie_bus_free_resource()"""
    if c.s['busy']:
        c.bad('unmap', 'BARs unmapped while a busy context may be inside')
    c.s['bars_kept'] = False


def prot_reset(c):
    """dhd_prot_reset(), dhd_clear(): the DMA rings are freed"""
    if c.s['ep_dma']:
        c.bad('dma', 'DMA rings freed while the endpoint may master DMA')
    c.s['prot_owed'] = False


def stop_host(c):
    """dhdpcie_stop_host_dev(): no cut while rc_cut_blocked"""
    if c.s['blocked'] and not c.m('stop_host_ignores_block'):
        return
    rc_cut(c, False, True)


def disable_device(c, users_live):
    """dhdpcie_disable_device(): RC check, MASTER readback, fallback cut.
    Leaves ep_dma set when MASTER was not confirmed clear with the link up
    and a timed-out drain kept the RC on."""
    s = c.s
    s['ep_dma'] = False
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
    rc = s['rc']
    s['linkdown'] = True
    if not drain(c):                    # the drain timed out
        if c.m('cut_after_failed_drain'):
            rc_cut(c, users_live, published=True)
            s['blocked'] = False        # (HEAD has no such flag)
            return
        if rc == UP:                    # RC kept on, link up, MASTER unknown
            s['ep_dma'] = True
        return
    rc_cut(c, users_live, published=True)   # IRQ and DPC stopped, then cut


def start_host(c):
    """dhdpcie_start_host_dev() -> exynos_pcie_pm_resume() (ex_poweron_locked):
    an RC up with its link is left alone; a lost link is power-cycled first,
    which the RC refuses while the cut is held."""
    s = c.s
    if c.m('poweron_cycles_blocked'):
        s['blocked'] = False            # round 12: cleared at every power-on
    if s['rc'] == UP:
        return 0
    if s['rc'] == PARTIAL:
        if s['blocked']:
            return ERR                  # -EBUSY: power-on needs a cycle, held
        rc_cut(c, False, True)
    if s['train_fail'] or not s['reg_on']:
        s['rc'] = OFF                   # a failed power-on powers the RC off
        return ERR
    s['rc'] = UP
    return 0


def unmap_bars(c):
    """dhdpcie_bus_unmap_bars(): no unmap while a context may be inside."""
    if c.s['blocked']:
        c.s['bars_kept'] = True
        return
    unmap(c)


def prot_teardown(c):
    """dhdpcie_bus_prot_teardown(): REG_ON low before freeing the rings under
    an endpoint that may master DMA; keep them if that fails."""
    s = c.s
    if s['ep_dma'] and not c.m('free_rings_dma_live'):
        set_power_low(c)
        if s['ep_dma']:
            s['prot_owed'] = True
            return
    prot_reset(c)


def power_on_prep(c):
    """dhdpcie_bus_power_on_prep(): redrain a held cut, then free what the
    last off kept (rings after an RC cut, BARs)."""
    s = c.s
    if s['blocked'] and not c.m('poweron_cycles_blocked') and not drain(c):
        return ERR                      # BCME_BUSY: power-on refused
    if s['prot_owed']:
        stop_host(c)                    # PERST: the endpoint stops mastering
        prot_reset(c)
    if s['bars_kept']:
        unmap(c)
    return 0


def devreset_off(c):
    """dhd_net_bus_devreset(TRUE) -> dhd_bus_devreset(TRUE)"""
    s = c.s
    if not c.m('no_rc_check') and s['rc'] != UP:
        s['linkdown'] = True            # idempotent off: teardown off the BARs
    drain(c, decides=not c.m('drain1_ignored'))   # dhdpcie_advertise_bus_cleanup()
    if s['bus'] != DOWN:
        c.mmio('dhd_bus_stop/intr disable/release')
    if c.m('unmap_before_master'):
        unmap(c)
        disable_device(c, users_live=False)
    else:
        disable_device(c, users_live=False)   # datapath stopped by the drain
        unmap_bars(c)
    prot_teardown(c)
    stop_host(c)                        # dhdpcie_bus_stop_host_dev()
    s['bus'] = DOWN
    ret = ERR if c.errors() else 0      # wrapper: "retrun error due to query errors"
    s['iface_err'] = False              # wrapper clears the recovery flags (flag TRUE)
    return ret


def devreset_on(c):
    """dhd_net_bus_devreset(FALSE) -> dhd_bus_devreset(FALSE)"""
    s = c.s
    if s['bus'] == DOWN:
        if power_on_prep(c) or start_host(c):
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
    s['ep_dma'] = False                 # the endpoint is reset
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
        if c.s['open_owed'] == 'wlan0':
            c.s['open_owed'] = None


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
        if s['open_owed'] == 'swlan0':
            s['open_owed'] = None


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
        s['ep_dma'] = False             # DL_Down resets the endpoint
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
    if s['ep_dma']:
        set_power_low(c)                # WLAN_REG_ON low stops the DMA
    if c.m('no_rc_check'):
        c.cfg_read('remove presence check')
    if s['bus'] != DOWN:
        c.mmio('dhd_detach teardown')
    op_close_swlan0(c)                  # unregister_netdev() closes what is left
    # dhd_detach(): the rings are freed unless the DMA may be live (leaked).
    if not s['ep_dma'] or c.m('remove_frees_dma_live'):
        prot_reset(c)
    # The instance ends (its contexts with dhd_detach()), and its RC hold.
    s.update(busy=False, blocked=False, bars_kept=False, prot_owed=False)


def probe(c):
    """dhdpcie_init() + dhd_register_if() registration Wi-Fi off. A new bus
    instance: no rc_cut_blocked, CTO off, deferred work (and any queued CTO
    recovery) new."""
    s = c.s
    s.update(force=False, linkdown=False, iface_err=False, bus=DOWN, up=False,
             wlan0=False, swlan0=False, hang=False, blocked=False, busy=False,
             ep_dma=False, prot_owed=False, bars_kept=False, open_owed=None,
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

def open_in_sleep(c, name, plain):
    """ndo_open while system sleep holds the radio (dhdpcie_netdev_op_begin()):
    the open aborts the sleep (pm_system_wakeup()) and either gets the radio
    once the resume or rollback releases it (choice 0), then opens as usual,
    or gives up after DHDPCIE_OPEN_WAIT_MS (choice 1): -EBUSY, nothing owed."""
    s = c.s
    if s[name]:
        return
    if c.m('open_no_abort'):
        released = False                # waits out a sleep nobody ends
    else:
        released = c.choose(2) == 0
    if released:
        plain(c)
    elif c.m('owed_open_retry'):
        s['open_owed'] = name           # round 12: redone after the sleep


def op_open_in_sleep(c):
    open_in_sleep(c, 'wlan0', op_open_wlan0)


def op_hotspot_in_sleep(c):
    """The same for swlan0 (dhd_static_if_open())."""
    open_in_sleep(c, 'swlan0', op_open_swlan0)


def op_radio_work(c):
    """dhd_radio_close_work() after a sleep: the owed off (not modelled here);
    round 12 also opened what was owed, unless it was opened meanwhile (a
    DOWN of the down netdev never reaches ndo_stop and left it owed)."""
    s = c.s
    owed, s['open_owed'] = s['open_owed'], None
    if owed == 'wlan0' and not s['wlan0']:
        op_open_wlan0(c)
    elif owed == 'swlan0' and not s['swlan0']:
        op_open_swlan0(c)


def op_sleep_wifi_off(c):
    """System sleep with Wi-Fi off (dongle_reset): dhdpcie_pci_suspend()
    redrains a held cut and refuses the sleep if a context is still there;
    the RC's suspend_noirq powers off an RC left on (refused while held),
    and resume_noirq powers it on again (no link with REG_ON low)."""
    s = c.s
    if s['bus'] != DOWN:
        return
    if not c.m('sleep_ignores_block'):
        if s['blocked'] and not drain(c):
            return                      # -EBUSY: sleep refused
    if s['rc'] == OFF:
        return
    rc_cut(c, False, True)              # ex_suspend_noirq()
    s['rc'] = UP if s['reg_on'] and not s['train_fail'] else OFF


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
    ('radio_work', bound_only(op_radio_work)),
    ('sleep_wifi_off', bound_only(op_sleep_wifi_off)),
]
# Only these bring an interface up ('enable': no interface up behind its user).
OPENING_OPS = {'open', 'hotspot_on', 'open_in_sleep', 'hotspot_in_sleep',
               'hal_restart'}
# The 'enable' property: each colliding open against the plain open.
ENABLE_PAIRS = [('open_in_sleep', 'open'), ('hotspot_in_sleep', 'hotspot_on')]


def run_all(state, fn, mut, heal=False):
    """All outcomes of fn on state over its internal choices."""
    out = []
    stack = [()]
    while stack:
        prefix = stack.pop()
        c = Ctx(state, mut, prefix, heal)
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
    if s['blocked'] and s['bus'] != DOWN:
        v.append(('inv', 'rc_cut_blocked with bus %s' % s['bus']))
    return v


def wifi_up(st):
    s = dict(zip(FIELDS, st))
    return (s['wlan0'] and s['up'] and s['bus'] == DATA and s['rc'] == UP and
            s['reg_on'] and not s['linkdown'])


def initial(mut):
    base = dict(reg_on=True, rc=UP, bus=DOWN, linkdown=False, iface_err=False,
                force=False, accel=False, wifi_on=True, up=False, wlan0=False,
                swlan0=False, fw_vif=False, hang=False, hw_fail=False,
                train_fail=False, blocked=False, busy=False, ep_dma=False,
                prot_owed=False, bars_kept=False, open_owed=None, bound=True,
                saved_bad=False, cto_en=False, cto_work=NOWORK)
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
            up0 = dict(zip(FIELDS, st))
            for nst, viol in results[name]:
                transitions += 1
                for kind, what in viol:
                    note(kind, what, st, [name])
                up1 = dict(zip(FIELDS, nst))
                if name not in OPENING_OPS and any(
                        up1[i] and not up0[i] for i in ('wlan0', 'swlan0')):
                    note('enable', 'an interface came up without an open by its '
                         'user', st, [name])
                if nst not in parent:
                    parent[nst] = (st, name)
                    depth[nst] = depth[st] + 1
                    q.append(nst)
        # enable: an open that meets sleep wins over it, or fails visibly.
        for slept, plain in ENABLE_PAIRS:
            a = {nst for nst, _ in results[slept]}
            b = {nst for nst, _ in results[plain]}
            if not b <= a:
                note('enable', '%s cannot end like %s' % (slept, plain), st, [slept])
            if not a <= b | {st}:
                note('enable', '%s leaves state behind when it fails' % slept,
                     st, [slept])

    # Liveness: hardware works again, then (bind if unbound and) one HAL restart.
    live_fail = 0
    for st in parent:
        s = dict(zip(FIELDS, st))
        s.update(hw_fail=False, train_fail=False)
        healed = tuple(s[f] for f in FIELDS)
        for nst, viol in run_all(healed, op_recover, mut, heal=True):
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
# In a Wi-Fi off: the first drain, then in disable_device the MASTER
# readback (1 = not confirmed clear), then the fallback's drain (1 = timed out).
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
        ([('open', ()), ('link_down', ()), ('hal_restart', (0, 1))], 'head12'),
    'R12-4 CTO on at runtime, CTO, forced off, on, recovery runs':
        ([('open', ()), ('cto_enable', ()), ('cto_irq', ()),
          ('if_del_fail_sleep', ()), ('close', ()), ('open', ()),
          ('cto_work', ())], 'head12'),
    'R12-5 Wi-Fi on collides with system sleep':
        ([('open_in_sleep', ())], 'head12'),
    # close choices: first drain, MASTER readback, fallback drain (1 = bad).
    'R13-2 Wi-Fi on gives up on sleep, user DOWN, radio work (stays down)':
        ([('open_in_sleep', (1,)), ('close', ()), ('radio_work', ())], 'head13', False),
    'R13-3 forced off, first drain times out, MASTER confirmed, restart':
        ([('open', ()), ('if_del_fail_sleep', ()), ('close', (1, 0)),
          ('hal_restart', ())], 'head13'),
    'R13-3 forced off, MASTER unconfirmed, fallback drain times out, restart':
        ([('open', ()), ('if_del_fail_sleep', ()), ('close', (0, 1, 1)),
          ('hal_restart', ())], 'head13'),
    'R13-4 off with the RC held, system sleep (context still there), restart':
        ([('open', ()), ('if_del_fail_sleep', ()), ('close', (1, 0)),
          ('sleep_wifi_off', (1,)), ('hal_restart', ())], 'head13'),
}


def scenario(steps, mut, want_up=True):
    st = initial(mut)
    ops = dict(OPS)
    viol = []
    for name, choices in steps:
        c = Ctx(st, mut, choices)
        before = dict(zip(FIELDS, st))
        ops[name](c)
        viol += c.viol
        st = c.state()
        after = dict(zip(FIELDS, st))
        if name not in OPENING_OPS and any(after[i] and not before[i]
                                           for i in ('wlan0', 'swlan0')):
            viol.append(('enable', 'an interface came up without an open by its user'))
    # A second HAL restart shows whether the failure is a loop.
    c = Ctx(st, mut, ())
    op_recover(c)
    return (wifi_up(st) or not want_up) and not viol, viol, wifi_up(c.state())


# --- lock wait-for graph (findings R12-2, R13-1) ------------------------------
#
# Each path is a list of steps: ('lock', L) blocks until L is free, ('unlock',
# L), ('wait', L) blocks until whoever holds L releases it without taking it
# (cancel_work_sync()/flush of a work, held by its handler; or the netdev
# reference wait, see TODO), and ('try', L, X) polls L but gives up while L's
# holder waits for X (round 12's dhd_deferred_rtnl_lock()).
# Locks: rtnl, net_if (dhd_net_if_mutex), wiphy (cfg80211 wiphy mutex, taken
# by the netdev notifier on register/unregister), work (the shared DHD
# deferred work), ifev (the IF event work), radio (the radio close work).
#
# TODO: the rtnl_unlock() after an unregister_netdevice() runs
# netdev_run_todo(): netdev_wait_allrefs_any() takes RTNL again (rebroadcast,
# linkwatch) and waits for the netdev's references, which holders of RTNL
# (linkwatch, notifiers) may need to drop: a wait on whoever holds RTNL.

TODO = [('lock', 'rtnl'), ('unlock', 'rtnl'), ('wait', 'rtnl')]


def lock_paths(mut, todo=True):
    m = mut.__contains__
    t = TODO if todo else []
    if m('if_events_on_deferred_work'):
        # Round 12 (162eb5691): IF_ADD/IF_DEL on the shared deferred work,
        # polling RTNL until a close waits for the work.
        ifev = [('lock', 'work'), ('try', 'rtnl', 'work'), ('lock', 'net_if'),
                ('lock', 'wiphy'), ('unlock', 'wiphy'), ('unlock', 'net_if'),
                ('unlock', 'rtnl')] + t + [('unlock', 'work')]
    elif m('worker_mutex_before_rtnl'):
        ifev = [('lock', 'ifev'), ('lock', 'net_if'), ('lock', 'rtnl'),
                ('lock', 'wiphy'), ('unlock', 'wiphy'), ('unlock', 'rtnl')] + t + \
               [('unlock', 'net_if'), ('unlock', 'ifev')]
    else:
        # dhd_if_event_work(): RTNL, then net_if; the todo runs with no lock.
        ifev = [('lock', 'ifev'), ('lock', 'rtnl'), ('lock', 'net_if'),
                ('lock', 'wiphy'), ('unlock', 'wiphy'), ('unlock', 'net_if'),
                ('unlock', 'rtnl')] + t + [('unlock', 'ifev')]
    if m('detach_mutex_before_rtnl'):
        detach = [('lock', 'net_if'), ('lock', 'rtnl'), ('lock', 'wiphy'),
                  ('unlock', 'wiphy'), ('unlock', 'rtnl')] + t + [('unlock', 'net_if')]
    else:
        detach = [('lock', 'rtnl'), ('lock', 'net_if'), ('lock', 'wiphy'),
                  ('unlock', 'wiphy'), ('unlock', 'net_if'), ('unlock', 'rtnl')] + t
    # __dhd_stop() of the primary (ndo_stop, the owed close, remove's close):
    # removes the vifs under net_if, drops the queued IF events, waits for
    # the deferred work; its caller's rtnl_unlock() runs the todo.
    close = [('lock', 'rtnl'), ('lock', 'net_if'), ('lock', 'wiphy'),
             ('unlock', 'wiphy'), ('unlock', 'net_if')]
    if m('close_waits_if_work'):
        close.append(('wait', 'ifev'))
    close += [('wait', 'work'), ('unlock', 'rtnl')] + t
    return {
        'close': close,
        'IF_ADD/IF_DEL': ifev,
        'deferred set_mac/mcast': [('lock', 'work'), ('lock', 'net_if'),
                                   ('unlock', 'net_if'), ('unlock', 'work')],
        # nl80211 del_interface -> P2P discovery delete (wl_cfg80211.c).
        'p2p delete': [('lock', 'rtnl'), ('lock', 'wiphy'), ('lock', 'net_if'),
                       ('unlock', 'net_if'), ('unlock', 'wiphy'), ('unlock', 'rtnl')] + t,
        # Private ioctl / ndo_open: wl_android_wifi_on/off.
        'wifi on/off': [('lock', 'rtnl'), ('lock', 'net_if'), ('unlock', 'net_if'),
                        ('unlock', 'rtnl')],
        'detach vif cleanup': detach,
        # dhd_radio_close_cancel() (remove, detach): no lock held.
        'remove/detach work cancel': [('wait', 'radio'), ('wait', 'ifev')],
        'detach deferred deinit': [('wait', 'work')],
        # dhd_radio_close_work(): the owed off under RTNL (a close).
        'radio work': [('lock', 'radio'), ('lock', 'rtnl'), ('lock', 'net_if'),
                       ('unlock', 'net_if'), ('wait', 'work'), ('unlock', 'rtnl')] +
                      t + [('unlock', 'radio')],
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


def lock_cycles(mut, todo=True):
    """Cycles of the wait-for graph that are real deadlocks: no lock held
    across every edge (a common outer lock serializes them), and no 'try'
    edge whose holder waits for the resource that makes it give up."""
    edges = lock_edges(lock_paths(mut, todo))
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
    'if_events_on_deferred_work':
        'IF_ADD/IF_DEL on the deferred work a close waits for, polling RTNL '
        '(round 12)',
    'close_waits_if_work': 'the close waits for the IF event work under RTNL',
    'worker_mutex_before_rtnl': 'IF_ADD/IF_DEL take net_if, then RTNL (round 11)',
    'detach_mutex_before_rtnl': 'detach removes vifs under net_if, then RTNL (round 11)',
}
LOCK_COMBOS = {
    'head12': ('worker_mutex_before_rtnl', 'detach_mutex_before_rtnl'),
    'head13': ('if_events_on_deferred_work',),
}


def lock_report(name, mut, todo=True):
    cyc = lock_cycles(set(mut), todo)
    if cyc:
        p = cyc[0]
        return cyc, 'CAUGHT: deadlock %s' % ' | '.join(
            '%s: holds %s, waits %s' % (e[3], e[0], e[1]) for e in p)
    return cyc, 'PASS'


def main():
    verbose = '-v' in sys.argv
    rc = 0
    for name, mut in [('fixed', ())] + [(k, (k,)) for k in LOCK_MUTANTS] + \
            list(LOCK_COMBOS.items()):
        cyc, verdict = lock_report(name, mut)
        print('locks %-28s %s' % (name, verdict))
        if bool(cyc) != (name != 'fixed'):
            rc = 1
            print('    UNEXPECTED')
    # The round-12 graph had no netdev todo: the round-12 code passed it.
    cyc, verdict = lock_report('head13', LOCK_COMBOS['head13'], todo=False)
    print('locks %-28s %s' % ('head13 without the todo', verdict))
    if cyc:
        rc = 1
        print('    UNEXPECTED')
    for title, spec in SCENARIOS.items():
        steps, head = spec[0], spec[1]
        want_up = spec[2] if len(spec) > 2 else True
        res = []
        for name, mut in (('fixed', ()), (head, COMBOS[head])):
            ok, viol, again = scenario(steps, set(mut), want_up)
            if ok:
                res.append(name + (' up' if want_up else ' ok'))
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
