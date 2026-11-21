# Crownlte secure-world hardware RNG

The Exynos Galaxy Note9 (SM-N960F) stock kernel exposes the CryptoManager
DTRNG as the `exyswd_rng` hwrng. The 6.12 ARM SMCCC TRNG driver cannot
bind on the crownlte PSCI 0.1 boot path. See [config parity](config-parity.md)
section 4.4 for the discovery path. This port registers the stock firmware
service with the 6.12 hwrng core so userspace can read `/dev/hwrng` and the
kernel can credit the source during CRNG seeding.

## Firmware interface

The vendor references below are from 4.9 commit
`8665533db42ea7d50a4e22796c8331844ff5e596` in
`/root/crownlte-hid-kernel` on gekko. Its build config at
`out/.config:2314-2316` enables `HW_RANDOM_EXYNOS_SWD` and
`EXYRNG_USE_CRYPTOMANAGER` and leaves `EXYRNG_FIPS_COMPLIANCE` off.

| Operation | x0 | x1 | x2 | x3 |
| --- | --- | --- | --- | --- |
| `HWRNG_INIT` | `0x82001012` | 0 | 0 | 0 |
| `HWRNG_GET_DATA` | `0x82001012` | 2 | 0 | 0 |
| `HWRNG_EXIT` | `0x82001012` | 1 | 0 | 0 |

The ID and subcommands come from 4.9 `include/linux/smc.h:87-92,120-124`.
The calls above come from `drivers/char/hw_random/exyswd-rng.c:153-157,
192-202,234-250,285-319`. Vendor `exynos_smc()` forwards x0–x3 to
`__exynos_smc()` and returns the 32-bit status
(`drivers/soc/samsung/exynos-smc.c:108-144`). The arm64 wrapper executes
`dsb sy; smc #0` and preserves the returned x0–x3 across snapshot logging
(`arch/arm64/kernel/exynos-smc.S:26-52`). The data path calls the wrapper
directly and stores the low 32 bits of x2 and then x3 as two native-endian
words (`drivers/char/hw_random/exyswd-rng.c:192-228`).

The port retains the barrier and calls `arm_smccc_smc()` directly with
x4–x7 zeroed. Those four registers have no defined arguments in the stock
four-argument interface. In the 6.12 tree the helper passes x0–x7 to
`smc #0` and stores x0–x3 in `arm_smccc_res.a0` through `.a3`
(`include/linux/arm-smccc.h:425-434,505-520,548` and
`arch/arm64/kernel/smccc-call.S:11-34`). The driver interprets the low
32 bits of `.a0` as signed status and copies the low 32 bits of `.a2`
and then `.a3` on successful data calls. The direct helper needs no PSCI
SMCCC-version discovery.

## Registration, retries and failures

The optional 4.9 FIPS startup test requests up to 129 `GET_DATA` operations
with x2 set to 1 and accepts status 5 as already tested. The stock crownlte
config skips this test and the `HWRNG_RESUME` subcommand
(`exyswd-rng.c:67-126,183-190,255-266,301-319`). The port registers the
hwrng without a synchronous startup transaction. The first read exercises
the ordinary INIT/GET_DATA/EXIT path and exposes bytes only after a
successful EXIT. A firmware that is slow to become ready can recover on
a later read. The hwrng fill thread waits up to 10 seconds after a failed
read before trying again (`drivers/char/hw_random/core.c:488-504`).

Blocking reads retry firmware status 2 within a 50 ms monotonic-time
budget for each INIT, GET_DATA or EXIT. The 100–200 µs sleep between
attempts avoids spinning on secure-world calls and gives firmware time
to make progress. A 50 ms window tolerates boot-time delays beyond the
earlier roughly 2 ms window while keeping each operation far below the
stock million-retry limit. It is an initial budget to measure on the
phone. A retry checks the deadline and stop conditions before backoff
and again before entering firmware. A late RETRY reply skips the sleep.
A scheduler delay can extend the read without triggering another SMC
past the deadline. This is a deadline per operation, and a read can
contain several operations.

The actual SMC runs with local IRQs disabled, as in the stock read path.
IRQs are restored before retry backoff. If a call stalls in secure world,
the calling CPU cannot service local interrupts while it is there, the
transaction mutex stays held, and suspend or shutdown can wait behind it.
The deadline cannot preempt a single SMC.

With FIPS off, neither 4.9 fail-policy symbol is selected. The fallback
panic helper compiles but the configured driver never calls it. The live
path attempts EXIT after INIT or GET_DATA returns TEST_ERROR (status 4)
and reports `-EAGAIN` (`drivers/char/hw_random/Kconfig:439-455` and
`exyswd-rng.c:41-65,89-103,162-180,214-250,263-266`).

The port retains `-EAGAIN` for INIT and GET_DATA health errors. It counts
terminal transaction errors and failed or timed-out EXITs toward 25
consecutive failures, using the value of stock `EXYRNG_MAX_FAILURES`.
A successful transaction that delivers bytes resets the streak. INIT
or GET_DATA timeout reports `-ETIMEDOUT` without advancing the streak,
so firmware readiness can recover. Each such read returns an error for
any data collected before the failed step. Hard EXIT failures, including
timeout, discard the sample and forget the current session. The next read
starts with INIT. A suspended or busy callback leaves the streak alone.
The driver logs failure statuses and, at 25, disables reads for the rest
of the boot. Disabled reads return `-EIO`. There is no kernel panic or
reset path in the driver.

## Nonblocking reads, system sleep and shutdown

A nonblocking callback uses a trylock and makes one attempt at each
firmware operation, without a sleep. The callback returns the following values.

- `0` for an empty request, lock contention, suspend pending or suspended,
  INIT RETRY, GET_DATA RETRY before collecting data, or a deferred EXIT.
- A positive byte count on success. A GET_DATA RETRY can return a short
  count of already collected bytes if EXIT succeeds.
- `-EAGAIN` for an INIT or GET_DATA health error, `-EIO` for other
  terminal errors or a disabled source, and `-ESHUTDOWN` once shutdown
  has started and the callback can acquire the lock.

A nonblocking EXIT that requests RETRY leaves a close pending for the next
usable read or suspend. It returns no data from that transaction.

The PM notifier sets a gate at `PM_SUSPEND_PREPARE`, before the kernel
freezes userspace (`kernel/power/suspend.c:408-425`). A reader already
in a RETRY loop checks this gate at its next step and releases its
locks. Userspace readers can then reach the normal syscall and freezer
boundary. The driver does not enter the freezer from its read callback
because it runs under the hwrng core's reading mutex and can also
hold the firmware transaction mutex. The core's hwrng fill thread is
non-freezable. Its read callbacks observe the same gates and return
without calling firmware while sleep is pending or in progress.

The device suspend callback publishes its own gate and takes the
transaction mutex as the final fence. If a reader left a session open,
suspend makes one EXIT attempt, as stock did. A failed EXIT logs and
counts toward the failure streak, clears the local session state and
leaves INIT for the next read. System sleep can proceed. A read that
reaches either gate returns `-EBUSY` in blocking mode and `0` in
nonblocking mode. In-flight reads can report a firmware error they
already observed. Device resume clears its own gate, and
`PM_POST_SUSPEND` clears the earlier gate, including on suspend abort.
The notifier applies the same sequencing to hibernation and restore.

Shutdown and device removal first cancel in-flight retries and wait for
the transaction mutex. With a pending close, they make one EXIT attempt
before setting the permanent stop flag. If EXIT fails, the driver logs
the status, drops local session state and continues teardown without
another SMC. The secure-world session can still be open. A new binding
would start with a fresh INIT.

## Entropy credit

The vendor driver sets `quality = 500` (`exyswd-rng.c:259-261`). The
4.9 arm64 cache line is 128 bytes, so the fill thread requests 128 bytes
per read. The 4.9 core also makes a separate early 16-byte read and mixes
it without credit through `add_device_randomness()`
(`arch/arm64/include/asm/cache.h` and
`drivers/char/hw_random/core.c:59-74,141-169,394-416`).

This port keeps the stock quality of 500 estimated entropy bits per 1024
input bits. The 6.12 arm64 fill buffer is 64 bytes, so the core credits
`64 * 8 * 500 / 1024 = 250` bits for each full read. CRNG initialization
needs 256 bits. This hwrng alone therefore needs two successful fill
reads. If other sources have already supplied at least six bits, one
fill read can suffice. Expect the enabled source to move `crng init done`
earlier when it contributes before the baseline CRNG is ready. Other
sources, firmware readiness, and fill-thread scheduling can make
the timestamps coincide. See `arch/arm64/include/asm/cache.h`,
`drivers/char/hw_random/core.c:31,475-513,523-552` and
`drivers/char/random.c:622-624,715-744,948-962` in 6.12.

To keep the hwrng available with zero entropy credit, add
`rng_core.default_quality=0` to the kernel command line. The core
declares `module_param(default_quality, ushort, 0644)` and uses it to
cap `rng->quality` at registration (`drivers/char/hw_random/core.c:46-53,
540-541`). Kbuild links the core as `rng-core.o` in
`drivers/char/hw_random/Makefile`, giving the built-in parameter its
`rng_core.` prefix. A zero credit setting still allows SMCs when the
DTB opts in.

## Per-DTB opt-in

`HW_RANDOM_EXYNOS_SWD` defaults off and remains built into the crownlte
config. The driver requires an enabled OF node matching
`samsung,exynos9810-cryptomanager-trng`. The arm64 OF platform code
populates the children of `/firmware`
(`drivers/of/platform.c:551-597`). A platform name match alone is
refused. The existing daily, trial and MM0a DTBs contain no opt-in node
and do not enable this driver.

**Complete the project's TEE/secure-world review before creating or
booting an opt-in trial image.** The review must cover the shipping
firmware version, this SMC ABI and session behavior across sleep.

After review, use the following wrapper as the DTS input to the trial
packer. This example opts in the int16 sleepu trial. For a different
reviewed trial, replace only the first include with its base DTS. Place
the wrapper and new output in the trial scratch directory. Set `KSRC`
and `KO` to the kernel source and its output directory before invoking
the project helper, which adds the Exynos DTS directory to the include
path.

```dts
#include "exynos9810-crownlte-romram-v23a-int16-sleepu.dts"
#include "exynos9810-crownlte-cryptomanager-trng.dtsi"
```

```sh
KSRC=/mnt/ssd/trng-sol KO=/mnt/ssd/trng-sol-out \
  /mnt/ssd/int14-tools/romram-src/build-dtb.sh \
  "$trial_dir/trng-optin.dts" "$trial_dir/trng-optin.dtb"
```

Verify the resulting DTB has `/firmware/rng` with
`compatible = "samsung,exynos9810-cryptomanager-trng"`. Give only this
new DTB to the reviewed trial pack job. The stock inputs and the MM0a
fixtures continue to use their original DTBs.

## Build-host tests

From the kernel root, run the shared driver logic against a mock backend.
Use an executable `TMPDIR` for UML.

```sh
TMPDIR=/mnt/ssd/trng-sol-tools tools/testing/kunit/kunit.py run \
  --build_dir=/mnt/ssd/trng-sol-tools/uml \
  --kunitconfig=drivers/char/hw_random/exyswd-rng.kunitconfig \
  --jobs=2 'exyswd-rng*'
tools/testing/crownlte/trng-mutants.py \
  --build-dir /mnt/ssd/trng-sol-tools/uml \
  --log-dir /mnt/ssd/trng-sol-tools/fix1-mutants --jobs 2
```

The suite checks register mapping, timed retries and recovery, OF
registration without a probe-time SMC, failure threshold and reset,
and EXIT recovery. It also checks nonblocking, suspended and shutdown
reads. One concurrent case starts device suspend while the mocked reader
is retrying. Another runs the prepare notifier while a reader is retrying
and checks that it returns before the device callback, skips the backoff
and stays gated until the post notifier. The mock clock and backoff
counter make retry deadlines and skipped sleeps deterministic. The mutant runner temporarily modifies this worktree's
driver and verifies a specific KUnit failure for each regression. Run it
without any other builds using this source tree.

The arm64 build checks the production SMC and platform-device linkage.
UML checks the shared logic using scripted results, and schema tests
validate the example and the opt-in DTB. Hardware timing, entropy and
secure-world behavior still need an on-phone run.

## First phone run

1. Verify the control boot with the untouched DTB does not register
   ExyRNG. On the reviewed trial DTB, look for
   `ExyRNG: hwrng registered` and check ExyRNG and secure-world logs for
   SMC errors and timeouts.
2. Check `/sys/class/misc/hw_random/rng_current` for `exyswd_rng` and
   verify that `dd if=/dev/hwrng of=/dev/null bs=32 count=1` completes.
3. Compare the monotonic `crng init done` timestamp over several cold
   boots of the same Image with and without the opt-in DTB. Keep the boot
   path, command line and userspace fixed for that comparison. Record
   the probe timestamp and any retry or timeout messages. An additional
   opt-in run with `rng_core.default_quality=0` can isolate the effect
   of entropy credit while leaving the firmware read path active.
4. Run several s2idle cycles, including one with a read active around
   suspend. Verify a successful read after each resume and check for
   SMC errors and source disable. Check reboot and power-off as well.

Watch for delays at firmware readiness, session close across system
sleep and any stall inside a call. A successful read cannot establish
the amount of entropy the hardware provides.
