#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Deliberate mutants of the route-model regions (region.inc).

Usage: mutants.py <region.inc> <outdir>
Writes <outdir>/<name>.inc for every mutant and runner control and prints
"<mutant|control>\t<name>\t<description>" per line. Each replacement must match
the region exactly once, so a mutant that no longer applies fails loudly
instead of silently testing unchanged code.
"""
import os
import sys

UNLOCK = "\tmutex_unlock(&system_transition_mutex);\n\treturn ret;"
TRYLOCK = ("\tif (!mutex_trylock(&system_transition_mutex))\n"
           "\t\treturn diag_arm_refuse(\"suspend in progress\", -EBUSY);\n")
CONSUME = ("\tif (atomic_xchg(&diag_arm_consumed, 1))\n"
           "\t\treturn diag_arm_refuse(\"duplicate\", -EALREADY);\n")
SETUP_CHECK = ("\tif (atomic_read_acquire(&diag_route) == RT_NONE)\n"
               "\t\treturn diag_arm_refuse(\"not set up\", -ENODEV);\n")
RESET_DISABLE = "\t\tret = -EIO;\n\t\tpr_emerg(TPR \"arm refused: reset-disable set"

MUTANTS = [
    ("timeout_after_firing", "panic_timeout stored after FIRING is published", [
        ("\tWRITE_ONCE(panic_timeout, 1);\n", ""),
        ("\treturn NOTIFY_DONE;\n}\n\nstatic ssize_t diag_arm_refuse",
         "\tWRITE_ONCE(panic_timeout, 1);\n\treturn NOTIFY_DONE;\n}\n\n"
         "static ssize_t diag_arm_refuse"),
    ]),
    ("no_cutoff", "notifier reads the word instead of turning STANDBY OFF", [
        ("atomic_cmpxchg(&diag_route, RT_STANDBY, RT_OFF) != RT_ARMED",
         "atomic_read(&diag_route) != RT_ARMED"),
    ]),
    ("store_set_not_cmpxchg", "arm store publishes ARMED with a plain set", [
        ("atomic_cmpxchg(&diag_route, RT_STANDBY, RT_ARMED) != RT_STANDBY",
         "(atomic_set_release(&diag_route, RT_ARMED), 0)"),
    ]),
    ("guard_accepts_armed", "guard resets on any route >= ARMED", [
        ("atomic_read(&diag_route) == RT_FIRING",
         "atomic_read(&diag_route) >= RT_ARMED"),
    ]),
    ("guard_halt_falls_through", "unlatched panic CPU takes the ordinary branch", [
        ("\t\tpr_emerg(TPR \"no panic decision latched; halt\\n\");\n\t\treturn NOTIFY_STOP;",
         "\t\tpr_emerg(TPR \"no panic decision latched; halt\\n\");\n\t\treturn NOTIFY_DONE;"),
    ]),
    ("leak_mutex_on_busy", "panic-in-progress refusal keeps the transition mutex", [
        (UNLOCK, "\tif (ret != -EBUSY)\n\t\tmutex_unlock(&system_transition_mutex);\n\treturn ret;"),
    ]),
    ("leak_mutex_on_eio", "reset-disable refusal returns before the unlock", [
        (RESET_DISABLE,
         "\t\tret = -EIO;\n\t\tif (ret) {\n\t\t\tpr_emerg(TPR \"arm refused: reset-disable "
         "set (PMU %#x = %#x mask %#x) (%zd)\\n\", off, val, mask, ret);\n"
         "\t\t\treturn ret;\n\t\t}\n\t\tpr_emerg(TPR \"arm refused: reset-disable set"),
    ]),
    ("no_trylock", "arm store does not exclude system transitions", [
        (TRYLOCK, ""),
        (UNLOCK, "\treturn ret;"),
    ]),
    ("errno_line_mismatch", "refusal line prints a value other than the one returned", [
        ("pr_emerg(TPR \"arm refused: %s (%d)\\n\", why, err);",
         "pr_emerg(TPR \"arm refused: %s (%d)\\n\", why, -EIO);"),
    ]),
    ("consume_after_parse", "a malformed write does not consume the one-shot", [
        (CONSUME, ""),
        (SETUP_CHECK, CONSUME + SETUP_CHECK),
    ]),
    ("no_setup_check", "store does not refuse before setup", [
        (SETUP_CHECK, ""),
    ]),
    ("uppercase_hex", "token parser accepts uppercase", [
        ("\tif (c >= 'a' && c <= 'f')",
         "\tif (c >= 'A' && c <= 'F')\n\t\treturn c - 'A' + 10;\n\tif (c >= 'a' && c <= 'f')"),
    ]),
    ("no_panic_cpu_read", "store skips its panic_cpu read: a store that missed the CPU "
     "stop can arm after a panic that found the route NONE (before setup)", [
        ("atomic_read(&panic_cpu) != PANIC_CPU_INVALID ||\n\t\t   ", ""),
    ]),
    ("no_panic_elsewhere_check", "ordinary reset never sees a panic on another CPU "
     "(the panic-in-progress check removed)", [
        ("\treturn cpu != PANIC_CPU_INVALID && cpu != raw_smp_processor_id() ? cpu : -1;",
         "\treturn (void)cpu, -1;"),
    ]),
    ("no_last_panic_check", "ordinary reset checks only right after the claim, "
     "not again before SWRESET", [
        ("\tif (diag_restart_panic_refused())\n\t\treturn NOTIFY_STOP;\n\tdiag_claim_issue();",
         "\tdiag_claim_issue();"),
    ]),
    ("panic_refusal_keeps_claim", "panic-in-progress refusal does not put the RESTART claim", [
        ("\tdiag_claim_put(ROLE_RESTART);\n\tpr_emerg(\"Diagnostic restart: panic in progress",
         "\tpr_emerg(\"Diagnostic restart: panic in progress"),
    ]),
]

# Controls of the runner itself: none of these is a failed check, so each
# must end in ERROR and never count as a kill (run.sh fails otherwise).
CONTROLS = [
    ("ctl_no_compile", "region does not compile", [
        ("\tif (c >= 'a' && c <= 'f')", "\tif (c >= 'a' && c <= 'f') not C"),
    ]),
    ("ctl_crash", "store dereferences NULL", [
        (CONSUME, "\t*(volatile int *)0 = 0;\n" + CONSUME),
    ]),
    ("ctl_exit_1", "store exits 1 without a check result", [
        (CONSUME, "\texit(1);\n" + CONSUME),
    ]),
    ("ctl_exit_3", "store exits with the check-failed code but no result", [
        (CONSUME, "\texit(3);\n" + CONSUME),
    ]),
    ("ctl_hang", "store never returns (runner timeout)", [
        (CONSUME, "\tfor (;;)\n\t\t__asm__ volatile(\"\" ::: \"memory\");\n" + CONSUME),
    ]),
]


def main():
    region, outdir = sys.argv[1], sys.argv[2]
    src = open(region).read()
    os.makedirs(outdir, exist_ok=True)
    for kind, table in (("mutant", MUTANTS), ("control", CONTROLS)):
        for name, desc, reps in table:
            text = src
            for old, new in reps:
                n = text.count(old)
                if n != 1:
                    sys.exit("%s %s: pattern found %d times: %r" % (kind, name, n, old))
                text = text.replace(old, new)
            with open(os.path.join(outdir, name + ".inc"), "w") as f:
                f.write(text)
            print("%s\t%s\t%s" % (kind, name, desc))


if __name__ == "__main__":
    main()
