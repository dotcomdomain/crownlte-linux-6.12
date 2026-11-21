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

## Startup, failure and suspend

The optional 4.9 startup test requests up to 129 `GET_DATA` operations with
x2 set to 1 and accepts status 5 as already tested. CryptoManager retries
status 2, while a health or KAT error takes the failure path
(`exyswd-rng.c:67-126`). The stock crownlte config skips that test and
the `HWRNG_RESUME` subcommand (`exyswd-rng.c:183-190,255-266,301-319`).
The port checks one ordinary INIT/GET_DATA/EXIT transaction at probe and
discards the sample before registering. This exercises the active ABI,
including its firmware health status, without invoking the FIPS-only calls.

The 4.9 fail-policy choice depends on FIPS mode
(`drivers/char/hw_random/Kconfig:439-455`). With it off, neither policy
symbol is selected, so the optional startup failure helper compiles the
fallback panic branch, and the configured driver never calls it
(`exyswd-rng.c:41-65,89-103,263-266`). The live stock path exits on
status 4 after INIT or GET_DATA and returns `-EAGAIN`
(`exyswd-rng.c:162-180,214-250`).

The port logs the failing command and firmware status, and disables the
source for the rest of the boot on a terminal SMC error, including health
and KAT failures. A failed startup transaction prevents registration. An
already registered source returns `-EIO` on subsequent reads. A failed
data transaction yields an error even if it had collected some data.
The driver still attempts EXIT after a successful INIT or the stock
INIT health error. This keeps a failure local to the hwrng source.

Blocking transactions retry firmware status 2 up to 20 total attempts
per operation with 50–100 µs sleeps between attempts. This replaces the
stock million-retry limit. INIT and GET_DATA timeout returns
`-ETIMEDOUT`, allowing later reads to retry. EXIT timeout disables the
source because the session state is unknown. A nonblocking read uses a
trylock and makes one attempt at each operation. A GET_DATA retry can
return bytes already collected after a successful EXIT. An EXIT retry
returns no bytes and leaves that close pending for the next usable read
or suspend.

The transaction mutex also guards system sleep. Suspend drains any
pending EXIT and marks the source suspended under the same lock. Reads
make zero SMCs while suspended. On resume the next read issues INIT and
starts a fresh transaction. Stock immediately issued INIT on resume
only when a read's session had been interrupted by suspend
(`exyswd-rng.c:285-319`). With whole transactions serialized, a reader
cannot span the sleep boundary. A terminal EXIT failure during suspend
disables the source, logs the error and lets system sleep proceed.

## Entropy credit and gating

The vendor driver sets `quality = 500` (`exyswd-rng.c:259-261`).
4.9 mixes its early 16-byte read without credit through
`add_device_randomness()`, then credits the fill thread at
`bytes * 8 * 500 / 1024` bits, rounded down
(`drivers/char/hw_random/core.c:64-74,141-169,394-416`).
The port keeps 500 estimated entropy bits per 1024 input bits to match
the stock credit on this firmware. In 6.12 the fill thread can contribute
to CRNG initialization as soon as the source registers. See
`drivers/char/hw_random/core.c:77-96,475-513,523-552` and
`drivers/char/random.c:948-962`. Zero would select the 6.12 default,
which is 1024 at stock settings. The value 500 is the vendor estimate
and requires on-device review alongside the firmware ABI.

`HW_RANDOM_EXYNOS_SWD` defaults off and requires the built-in hwrng core,
arm64 and Exynos 9810 support. The crownlte config enables it. As in 4.9,
the driver registers its own platform device, with an additional
`samsung,crownlte` root-compatible check before either platform
registration. This uses the existing board identity for a firmware-only
service and avoids a new DT ABI. It applies to crownlte DTBs used with the
enabled Image. The daily and int16 DTBs rebuilt byte-for-byte against
int17. Both MM0a binaries also match the decompressed committed fixtures.

## Build-host tests

Run the mock suite from the kernel root (set `TMPDIR` to an executable
location for UML).

```sh
TMPDIR=/mnt/ssd/trng-sol-tools tools/testing/kunit/kunit.py run \
  --build_dir=/mnt/ssd/trng-sol-tools/uml \
  --kunitconfig=drivers/char/hw_random/exyswd-rng.kunitconfig \
  --jobs=2 'exyswd-rng*'
```

Each scripted call checks the function ID, arguments, expected command,
the held transaction mutex and the suspended flag. The suite covers the
following behavior.

| Case | Checks |
| --- | --- |
| Read | INIT/GET_DATA/EXIT, register word order and truncation, empty read, and a final partial word pair with buffer guards |
| Retry | Retry status 2 at INIT, GET_DATA and EXIT |
| Retry limit | Exactly 20 failed INIT attempts, followed by a successful later transaction |
| Startup | Successful ordinary startup transaction after a retry and no remaining open session |
| Startup failure | Rejected KAT status, session close and subsequent disabled read |
| INIT health failure | EXIT is still attempted and the source stays disabled |
| Data health failure | An error after some good data, EXIT, and sticky disable across sleep |
| EXIT failure | A terminal EXIT error rejects the sample and disables the source |
| Sleep | A pending EXIT is retried before suspend, both read modes issue zero SMCs during sleep, and the first post-resume read opens a new session |
| Nonblocking | Lock contention, INIT retry without a second call, a short read on GET_DATA retry, and normal nonblocking success |

Four one-at-a-time changes to the driver were rejected by the same suite.

| Deliberate change | Test that catches it |
| --- | --- |
| Swap the x2 and x3 words | Read |
| Skip latching disabled after a terminal status | Data health failure |
| Skip the suspended check in the read path | Sleep |
| Retry GET_DATA and EXIT in nonblocking mode | Nonblocking and sleep |

The unchanged driver passed all ten cases after restoring the source.

The arm64 build checks compilation and linkage of the production SMC and
platform-device paths. UML exercises the shared driver logic against
scripted results. It cannot validate secure-world behavior, sample entropy,
actual sleep timing or the arm64 register path at runtime.

## First phone run

**Complete review on the project's TEE/secure-world track before
booting this build on the phone.** The driver makes a vendor SMC starting
at probe. Review the exact firmware version, expected services and
sleep behavior against the 4.9 evidence.

1. Confirm the boot log has `ExyRNG: hwrng registered` and inspect all
   ExyRNG/secure-world messages for SMC errors and retries.
2. Confirm `/sys/class/misc/hw_random/rng_current` contains `exyswd_rng`.
   Read a small block from `/dev/hwrng`, for example
   `dd if=/dev/hwrng of=/dev/null bs=32 count=1`, and verify it completes.
3. Compare the monotonic timestamp of `crng init done` with one from the
   same boot path and userspace using an Image without the driver.
4. Run several s2idle suspend/resume cycles, including one with a reader
   active around suspend. Recheck `rng_current`, read again after every
   resume and check the logs for any SMC error, timeout or source disable.

A single SMC can still stall or fault inside firmware. The Linux retry
bound starts applying only after the firmware returns. Early probe
readiness, the secure session lifetime across s2idle and the credited
entropy rate need hardware validation. Read success alone says little
about entropy. Use the build without this driver if the firmware
misbehaves or the source interferes with sleep.
