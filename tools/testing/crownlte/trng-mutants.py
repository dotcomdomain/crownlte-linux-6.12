#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check that targeted regressions fail their intended UML KUnit cases."""

import argparse
import os
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parents[3]
DRIVER = ROOT / 'drivers/char/hw_random/exyswd-rng.c'
KUNITCONFIG = DRIVER.with_suffix('.kunitconfig')

# Each replacement is applied to the unmodified driver.
MUTANTS = [
    ('register-order', 'exyswd_read_test',
     'words[0] = (u32)res.a2;\n\t\twords[1] = (u32)res.a3;',
     'words[0] = (u32)res.a3;\n\t\twords[1] = (u32)res.a2;'),
    ('short-timeout', 'exyswd_retry_limit_test',
     '#define EXYSWD_TIMEOUT_MS\t50', '#define EXYSWD_TIMEOUT_MS\t2'),
    ('probe-read', 'exyswd_register_unready_test',
     '\treturn register_rng(dev, &trng->rng);',
     '''	{
		u32 sample[2];

		if (exyswd_read(&trng->rng, sample, sizeof(sample), true) < 0)
			return -EIO;
	}

	return register_rng(dev, &trng->rng);'''),
    ('platform-fallback', 'exyswd_of_gate_test',
     '''	if (!of_match_device(exyswd_of_match, dev) || !of_device_is_available(dev->of_node))
		return -ENODEV;''',
     '''	if (!of_match_device(exyswd_of_match, dev) || !of_device_is_available(dev->of_node))
		dev_dbg(dev, "allowing platform fallback");'''),
    ('retry-during-suspend', 'exyswd_suspend_race_test',
     '''		ret = exyswd_check(trng, draining, retry ? deadline : 0);
		if (ret)
			return ret;
		if (retry) {
			exyswd_backoff(trng);
			ret = exyswd_check(trng, draining, deadline);''',
     '''		ret = exyswd_check(trng, draining || retry, retry ? deadline : 0);
		if (ret)
			return ret;
		if (retry) {
			exyswd_backoff(trng);
			ret = exyswd_check(trng, true, deadline);'''),
    ('ignore-prepare', 'exyswd_pm_notifier_test',
     '\tcase PM_SUSPEND_PREPARE:\n', ''),
    ('backoff-before-check', 'exyswd_retry_limit_test',
     '''		ret = exyswd_check(trng, draining, retry ? deadline : 0);
		if (ret)
			return ret;
		if (retry) {
			exyswd_backoff(trng);
			ret = exyswd_check(trng, draining, deadline);
			if (ret)
				return ret;
		}''',
     '''		if (retry)
			exyswd_backoff(trng);
		ret = exyswd_check(trng, draining, retry ? deadline : 0);
		if (ret)
			return ret;'''),
    ('ignore-suspend', 'exyswd_sleep_test',
     'WRITE_ONCE(trng->suspend_pending, true);',
     'WRITE_ONCE(trng->suspend_pending, false);'),
    ('disable-on-first-error', 'exyswd_failure_streak_test',
     '#define EXYSWD_MAX_FAILURES\t25', '#define EXYSWD_MAX_FAILURES\t1'),
    ('keep-failure-streak', 'exyswd_failure_streak_test',
     'trng->failures = 0;', 'trng->failures += 0;'),
    ('accept-failed-exit', 'exyswd_exit_failure_test',
     '\tif (close_ret) {', '\tif (close_ret && close_ret != -EIO) {'),
    ('nonblocking-retry', 'exyswd_nonblocking_test',
     '\t\tif (!wait)\n\t\t\treturn -EAGAIN;',
     '''		if (!wait) {
			if (cmd == EXYSWD_INIT)
				return -EAGAIN;
			deadline = ktime_add_ms(exyswd_now(trng), EXYSWD_TIMEOUT_MS);
		}'''),
    ('ignore-shutdown', 'exyswd_shutdown_test',
     'if (trng->stopped || (!draining && READ_ONCE(trng->stop_pending)))',
     'if (false)'),
    ('skip-final-exit', 'exyswd_shutdown_test',
     '\texyswd_drain(trng);\n\ttrng->stopped = true;', '\ttrng->stopped = true;'),
]


def run_suite(build_dir, log_dir, jobs, name, expected_failure=None):
    log = log_dir / f'{name}.log'
    command = [
        str(ROOT / 'tools/testing/kunit/kunit.py'), 'run',
        f'--build_dir={build_dir}', f'--kunitconfig={KUNITCONFIG}',
        f'--jobs={jobs}', '--timeout=60', 'exyswd-rng*',
    ]
    with log.open('w') as output:
        result = subprocess.run(command, cwd=ROOT, stdout=output, stderr=subprocess.STDOUT,
                                env=dict(os.environ, TMPDIR=str(log_dir)), check=False)
    text = log.read_text()
    summary = re.search(r'Testing complete\. Ran .*', text)
    if (not summary or 'Starting KUnit Kernel' not in text or
            re.search(r'crashed:|errors:', summary.group())):
        raise SystemExit(f'{name} did not complete a KUnit run. See {log}')
    if expected_failure:
        failure = re.search(rf'\[FAILED\] {re.escape(expected_failure)}$', text, re.M)
        if result.returncode != 1 or not failure:
            raise SystemExit(f'{name} did not fail {expected_failure}. See {log}')
        print(f'{name} failed {expected_failure} as expected. {summary.group()}', flush=True)
    elif result.returncode or '[PASSED] exyswd-rng' not in text:
        raise SystemExit(f'{name} failed. See {log}')
    else:
        print(f'{name} passed. {summary.group()}', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True, help='UML output directory')
    parser.add_argument('--log-dir', type=Path, required=True, help='scratch and test logs')
    parser.add_argument('--jobs', type=int, default=2, help='parallel UML build jobs')
    args = parser.parse_args()
    build_dir = args.build_dir.resolve()
    log_dir = args.log_dir.resolve()
    log_dir.mkdir(parents=True, exist_ok=True)

    original = DRIVER.read_bytes()
    run_suite(build_dir, log_dir, args.jobs, 'baseline')
    for name, test, old, new in MUTANTS:
        old, new = old.encode(), new.encode()
        if original.count(old) != 1:
            raise SystemExit(f'{name} did not match exactly once in {DRIVER}')
        try:
            DRIVER.write_bytes(original.replace(old, new, 1))
            run_suite(build_dir, log_dir, args.jobs, name, test)
        finally:
            DRIVER.write_bytes(original)

    run_suite(build_dir, log_dir, args.jobs, 'restored')


if __name__ == '__main__':
    main()
