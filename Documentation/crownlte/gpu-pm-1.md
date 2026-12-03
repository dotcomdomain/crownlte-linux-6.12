# GPU PM 1: Mali system suspend/resume (crownlte-gpu-pm-1)

Branch `crownlte-gpu-pm-1`, from `crownlte-eff-1` cf1db40a7 (Sol R3 approved). Build-only:
nothing here ran on the phone.

## 1. Problem

`mali_exynos9810_platform.c` registered a PM notifier that returned `NOTIFY_BAD` on
`PM_SUSPEND_PREPARE` while the GPU was bound ("G3D domain sleep handling not ported (stage
1)"). So int10 and every daily build refused every system suspend, s2idle included.

## 2. What 4.9 does (`/root/crownlte-hid-kernel`, Mali bv_r38p1 + `drivers/gpu/arm/exynos`)

| Step | 4.9 |
|---|---|
| system `.suspend` | kbase `kbase_device_suspend()` → `kbase_pm_suspend()`. This stops job scheduling, waits for the active count to reach 0, then powers the GPU off through `power_off_callback`. Then `kbase_pm_metrics_stop()`. |
| platform suspend | `power_suspend_callback = gpu_power_suspend` (`exynos/mali_exynos_kbase_entrypoint.c:368,499`) → `gpex_pm_suspend()` (`frontend/gpex_pm.c:188`). It drops the GPU's MIF QoS (`gpex_qos_set_from_clock(0)`) and calls `pm_runtime_suspend()`. |
| runtime off | `gpex_pm_runtime_off_prepare()` (`gpex_pm.c:356`): `gpex_dvfs_stop()` (the 30 ms DVFS work), `gpex_clock_prepare_runtime_off()` (time-in-state only), QoS 0. Then genpd switches `pd-embedded_g3d` off: `cal_pd_control(0xb1380008, 0)` with the DTZPC save SMC. `gpexbe_smc_notify_power_off()` is a no-op (`CONFIG_MALI_EXYNOS_SECURE_SMC_NOTIFY_GPU` is not set). |
| system `.resume` | `kbase_device_resume()` → `kbase_pm_resume()` → power-on through `power_on_callback` (there is **no** `power_resume_callback`). `gpex_pm_power_on()` → `pm_runtime_get_sync()` → domain on (DTZPC restore) → `gpex_dvfs_start()`. kbase resets the GPU because its state was lost. `kbase_pm_metrics_start()`. |
| SysMMU | none for G3D: the Mali MMU belongs to kbase and is reprogrammed on power-on |

## 3. What gpu-pm-1 does

| Step | 6.12 gpu-pm-1 | Code |
|---|---|---|
| veto | **removed**. The PM notifier now only acts on `PM_POST_SUSPEND`, as a fallback that unblocks DVFS if a suspend ended without a GPU power-on. | `mali_exynos9810_pm.c` `xg_pm_notify` |
| system `.suspend`/`.resume` | kbase's own `kbase_pm_ops`, unchanged | `bv_r38p1/mali_kbase_core_linux.c:5471,5506` |
| `power_suspend_callback` | `xg_power_suspend()`, registered like 4.9's `gpu_power_suspend`. It runs `xg_dvfs_suspend()` then `xg_pd_suspend()`, and marks the next power-on as "state lost". | `mali_exynos9810_pm.c`, `mali_exynos9810_platform.c` |
| DVFS stop | `xg_dvfs_suspend()`, in order: (1) park the kbase metrics timer (the eff-1 parking flag, so the power-on restarts it for a full period, as the eff-1 R2 restart does); (2) block DVFS work: `sys_suspended` stops `xg_kick()` and `xg_set_work_fn()`, and the idle and set works are cancelled synchronously; (3) apply the lowest allowed level while the domain is still on (the runtime idle drop, done now); (4) set the MIF floor request to 0 (4.9 QoS 0). | `mali_exynos9810_dvfs.c` |
| G3D domain off | `xg_pd_suspend()`. This is the runtime path's own `xg_pd_off_locked()` → `cal_pd_control(0xb1380008, 0)`, called synchronously after `cancel_delayed_work_sync(pd_off_work)`. It runs only with `samsung,g3d-power-control = "runtime"`, no failure latch, and the GPU idle (`xg_pd_may_power_off()`). Otherwise the domain is kept and the reason is logged. A failed off is latched (no further offs), and the GPU is reset at the next on. | `mali_exynos9810_pd.c` |
| resume | kbase powers on through `power_on_callback`, as 4.9. `xg_pd_power_on()` switches the domain on (DTZPC restore). Then `xg_pm_power_on_done()` clears `sys_suspended`, restores the MIF floor of the current level, kicks the governor and returns "state lost" (kbase resets the GPU). The first power-on after any suspend always resets, also when the domain stayed on (a deep sleep may cut it). | `mali_exynos9810_pm.c`, `mali_exynos9810_platform.c` |
| metrics | parked at suspend. The resume power-on unparks it (drops the parked gap, full-period restart). kbase's `kbase_pm_metrics_start()` after that is a no-op because the timer is already on. | eff-1 logic, unchanged |
| clocks | CMU_G3D (PLL_G3D, user mux) is written only by PMUCAL inside `cal_pd_control`, as on 4.9. The domain-on path re-checks the G3D rate (existing). | `mali_exynos9810_pd.c` |
| SysMMU | none (as 4.9) | — |
| deep sleep | sleep-1 (`/mnt/ssd/sleep/src`, `Documentation/crownlte/sleep-1.md` gap G12, section 6.4): CMU_G3D is in BLK_G3D's always-on part, so no G3D gate is needed and the domain may be on or off at SYS_SLEEP. With gpu-pm-1 it is off (runtime mode), as on 4.9. | — |

Every step is bounded:
- `kbase_pm_suspend()` waits only for running atoms: job scheduling is stopped first, and kbase's job timeouts bound it.
- `cal_pd_control` and the ACPM/PMUCAL/SMC calls are the bounded calls the runtime path already uses on hardware since the v23a runtime DTBs.
- The `cancel_*_sync` calls wait for work items that are themselves bounded.

### 3.1 GPU-only failure state

`xg_pm_power_on_done()` decides after every kbase power-on whether kbase may touch GPU
registers. It allows access only if both hold:

- the power-on did not fail; that result is passed on from `xg_pd_power_on()` through
  `xg_power_on()`;
- `xg_pd_usable()` passes: PMU domain on, G3D rail status on (PWR_EMBEDDED_G3D bit 0, the same
  check as the transition verifier; it reads 0x1 at probe and after every logged power-on in
  the int7/S2 trial logs), CMU_G3D user mux on the G3D clock, and no incomplete transition.

Incomplete transitions (r1, Sol R1-S1/S2):
- `cal_pd_control(.., 1)` runs the ACPM rail update, PMUCAL `embedded_g3d_on` (PLL_G3D, mux,
  CONFIGURATION, wait STATUS), then the DTZPC restore SMC. A DTZPC failure therefore leaves the
  domain on with its clock selected.
- Any failed or unverified power-on sets `pd_incomplete`, cleared only by a complete, verified
  transition.
- While it is set, the domain-on shortcut in `xg_pd_on_locked()` is skipped. Each attempt reruns
  the whole approved on-sequence: same gates, at most two attempts per 5 s (`XG_PD_RETRY_MS`),
  and inside that window the failure is reported without an attempt.

If access is not allowed (the domain failed to switch on, a restore failed part-way, or
`samsung,g3d-power-control` is off and a sleep cut the domain), it does the following:

- sets `kbdev->reg_fenced` (new field, `bv_r38p1/mali_kbase_defs.h`). After that
  `kbase_reg_read()` returns 0 and `kbase_reg_write()` is dropped
  (`device/backend/mali_kbase_device_hw_jm.c`; every kbase register access goes through these
  two).
- GPU_ID then reads 0, so `kbase_is_gpu_removed()` is true. kbase's wait loops (L2/shader power,
  cache clean, MMU, reset) already check it, built for an arbiter-removed GPU, so they bail out
  or time out. No bus access reaches an unpowered block, so there is no SError and no hang.
- the power-on reports no reset, because a reset against a fenced GPU would only time out. The
  reset owed after a system suspend (`sys_resume_reset`) stays pending until a usable power-on
  can return it, whether or not that power-on is the resume one: the `PM_POST_SUSPEND` fallback
  may have cleared `sys_suspended` first (r1, Sol R1-S3).
- `xg_pd_power_on()` retries the domain at most every 5 s (`XG_PD_RETRY_MS`; two bounded
  `cal_pd_control` calls per attempt). The first power-on that finds the domain usable lifts
  the fence and has kbase reset the GPU. This recovery is best effort.
- this replaces the old `dev_crit("... GPU register access will fault")`, which then let kbase
  touch the dead block. That also covers runtime power-on failures, not only resume.

What Android does with a lost GPU:
- GLES/Vulkan calls in apps fail or time out: kbase atoms time out and come back with errors,
  which userspace reports as context lost / `VK_ERROR_DEVICE_LOST`.
- SurfaceFlinger's RenderEngine is GPU-based, so client composition fails. SurfaceFlinger then
  aborts, init restarts it, and its `onrestart` restarts zygote: a framework soft restart, with
  the UI going black and coming back.
- If the GPU stays lost, that loop repeats. Whether init then reboots depends on whether this
  Lineage build marks SurfaceFlinger `critical` (not checked: its `surfaceflinger.rc` was not
  available on gekko).
- The kernel stays up, and serial/adb/pstore keep the logs. The way out is a reboot.
- There is no GPU-less fallback for the UI on Android.

### 3.2 Hardware writes and their gates

| Write | When | Gate |
|---|---|---|
| `cal_pd_control(0xb1380008, 0/1)`: ACPM FUNC_UPDATE type 3 reg 0x2a val 0x00/0xc0 mask 0xc0 (APM: PMU PWR_EMBEDDED_G3D 0x4678, S2MPS18 B6CTRL bits 3:2); PMUCAL `embedded_g3d_off/on` (CMU_G3D PLL_CON0/2, MUX_CLKCMU_EMBEDDED_G3D_USER, PMU EMBEDDED_G3D_CONFIGURATION 0x4040); DTZPC SMC 0x82000410(0/1, 0x17410204) | suspend (off), resume power-on (on), runtime as before | DT `samsung,g3d-power-control = "runtime"`, only the 4.9 cal-id/SMC values, and the owner-approved exact-rail G3D gate (S2MPS18 node `samsung,g3d-rail-update`; without it `cal_pd_control` fails with -EPERM before any PMU write). The failure latch stops further offs. **Unchanged path; no new PMIC/ACPM write.** |
| `cal_dfs_set_rate(dvfs_g3d, lowest level)` (ACPM DVFS) | suspend, if the level is not already the lowest and the domain is on | DVFS enabled, not held by the self-test (existing path) |
| MIF floor `dev_pm_qos_update_request()` → MIF devfreq (ACPM) | suspend (0), resume (the current level's floor) | existing request, existing path |
| GPU registers (kbase: power-down at suspend, reset/L2/AS restore at resume) | kbase's own suspend/resume | kbase; fenced while the domain is not usable |

## 4. System-suspend veto audit (int10 = this branch's base; sleep-1 differences noted)

| # | File:line | Mechanism | Blocks when | Effect | Legitimate? | Track |
|---|---|---|---|---|---|---|
| 1 | `drivers/gpu/arm/exynos9810/mali_exynos9810_platform.c:63-75` (int10) | PM notifier `NOTIFY_BAD` | always, while the GPU is bound | every suspend fails (s2idle too) | **no**: **removed in gpu-pm-1** (section 3) | GPU |
| 2 | `drivers/ufs/core/ufshcd.c:3054-3066` + `ufshcd-readonly.h:29-31` | read-only diagnostic guard (`CONFIG_SCSI_UFS_CROWNLTE_DIAGNOSTIC_RO=y` + DT `crownlte,read-only-diagnostic`, present in both eff1/gpupm1 DTBs). It lets START STOP UNIT through only with power condition START/ACTIVE and rejects SLEEP 0x20 / POWERDOWN 0x30 with DATA_PROTECT | the UFS wlun suspend sends SSU SLEEP | every suspend fails (s2idle too): sleep-1 gap G4 | **no** for a daily driver (a diagnostic guard) | UFS: fixed in sleep-1 (`crownlte,deep-sleep-link-off` passes exactly the system-PM SSU) |
| 3 | `drivers/soc/samsung/exynos9810-abox-a2.c:3049-3073` (`a2_pm_check`, from `a2_pm_prepare` :3078) | `.prepare` -EBUSY | a PCM stream or UAIF is open | suspend aborted, the PM core retries | **yes**: 4.9 `abox_pm_notifier` refuses too | audio |
| 4 | same | `.prepare` -EBUSY | A2 bring-up or the post-resume service boot is pending or running | suspend aborted | **yes**: bounded boot window (90 s/30 s bounds) | audio |
| 5 | same | `.prepare` -EBUSY | SysMMU fault hold or pd-aud lost (the boot is ending) | suspend aborted | **yes**: fault state | audio |
| 6 | `drivers/watchdog/s3c2410_wdt.c:1748-1790` | `.suspend` -EIO/-EBUSY | only with DT `samsung,keep-armed-in-suspend` (absent in eff1/gpupm1; sleep-1 uses a deep-only variant): reset disabled, petting stopped for good, timeout or readback failure | suspend fails | **yes**: fault states only | watchdog / sleep-1 |
| 7 | `drivers/devfreq/exynos9810-bus-provider.c:975-990` | `suspend_late` -EBUSY/-ERANGE | bus retired, not ACTIVE, MIF/INT suspend order violated (`bus_pm_order` :882), or the cap preflight is out of range | suspend fails | **yes**: consistency/fault guard | devfreq |
| 8 | `drivers/devfreq/exynos9810-mif-bts.c:245-270` | `suspend_noirq` -ERANGE/-EIO | BTS faulted or rate out of range | suspend fails | **yes**: fault | devfreq |
| 9 | `drivers/devfreq/exynos9810-acpm-devfreq.c:478-499` | `.suspend` error | the ACPM FVP release or the forced suspend frequency fails | suspend fails | **yes**: ACPM failure (4.9 sets the same suspend freq) | devfreq |
| 10 | `drivers/pinctrl/samsung/pinctrl-exynos.c:944` (syscore) | sleep refused | the PMU 0x60C EINT wake-mask write/readback fails | suspend fails late | **yes**: fault (S3 wake mask) | sensors S3 / sleep-1 |
| 11 | `drivers/gud/gud-exynos9810/MobiCoreDriver/main.c:325` | notifier returns `mc_scheduler_suspend()`'s int | only with the TEE node enabled (`samsung,exynos-tee` is **disabled** in eff1/gpupm1) | would abort if the TEE scheduler cannot suspend | n/a now (4.9 code); re-audit when the TEE is enabled | TEE |
| 12 | `drivers/soc/samsung/exynos9810-pm.c:913` (`platform_suspend_ops`) | no node in eff1/gpupm1 DTBs | — | no `deep`: `mem` runs as s2idle | not a veto | sleep-1 adds deep |
| 13 | `drivers/sensorhub/brcm/bbdpl/bbd.c:1678` notifier, `bcm_gps_spi.c:1447` suspend, ssp/bbd wakelocks (`ssp_bbd.c:136`, `ssp_data.c:619,863,869`, `bbd.c:1036`) | NOTIFY_OK; no refusal; wakelocks paired or timed (0.3-1 s); the patch wakelock is released at patch end and at teardown | — | none | yes | sensors |
| 14 | `drivers/net/wireless/bcmdhd_101_16/dhd_linux.c:933` notifier + DHD wake locks | no veto. Timed wake locks with the Samsung flags (4.9 parity); not audited lock by lock | — | can delay, does not refuse | yes (parity) | Wi-Fi |
| 15 | `drivers/misc/samsung-bcm43xx-bt.c:1244`, `drivers/pci/controller/dwc/pcie-exynos9810.c:1118`, `sound/soc/samsung/crownlte/star-a5.c:1985`, `drivers/cpuidle/cpuidle-exynos9810.c:1007`, `drivers/iio/adc/exynos_adc.c:1180` | quiesce / power the link off / `snd_soc_suspend` / syscore / clock off | never refuse | — | none | yes | BT, PCIe, audio, cpuidle, ADC |
| 16 | DPU (`dpu_9810`), touch `sec_ts_y771.c` | no system PM ops | — | do not refuse, but keep scanning or powered during s2idle (power, not a veto) | **no** for power | display (sleep-1 G5/G10), touch |
| 17 | diagnostics: A2 PM trial, idle-stats, mali self-test, GPU PM trial (new) | — | the mali self-test holds the kbase active count ≤ 3 s (kbase suspend waits); the GPU PM trial is freezable work (a real suspend waits for an in-flight cycle, < 1 s) | short delays only | yes (trial DTBs only) | diagnostics |

Out of scope here, for the owning tracks:
- #2 UFS (sleep-1 has the fix; until it merges, every suspend still fails at UFS, so gpu-pm-1
  alone does not make int10 suspend);
- #16 display/touch power in s2idle;
- #11 when the TEE comes back;
- #14 a lock-by-lock DHD wakelock audit.

## 5. Trial opt-in and counters

- DT `samsung,gpu-pm-test-ms` on the gpu node (20-600 s). The trial DTB sets it to 160 s:
  after the int10 self-tests (A5 90 s, audio PM 130 s, shub report 150 s), before the eff1
  idle-stats windows (180 s).
- It runs once on `system_freezable_wq`. The steps mirror `kbase_device_suspend()`/
  `kbase_device_resume()` without a real system suspend:
  1. `kbase_pm_suspend()`;
  2. `kbase_pm_metrics_stop()`;
  3. check: the power_suspend callback ran once, DVFS parked and blocked, the G3D domain off
     (runtime mode);
  4. hold 50 ms;
  5. `kbase_pm_resume()`, then `kbase_pm_metrics_start()`;
  6. `kbase_pm_context_active()`. Then check, after a GPU power-up of at most 200 ms: the resume
     power-on counted, DVFS unblocked, no fence, GPU_ID equal to the probe value, domain usable;
  7. `kbase_pm_context_idle()`.
- Result line: `mali PM trial: PASS suspend_ms=… cycle_ms=… pd="off" gpu_id=0x… suspends=1
  resumes=1`, or `FAIL <reason> …`.
- `/sys/kernel/gpu/gpu_pm` (0444) shows: `suspends`, `resumes`, `pd_off`, `pd_already_off`,
  `pd_kept`, `pd_fail`, `late_resume`, `last_pd`, `power_control`, `pd_dead`, `fenced`,
  `fences`, `unfences` and `trial`.
- `mali exynos9810: system suspend N: DVFS parked, MIF floor 0, G3D domain <outcome>, <us> us`
  is logged for the first 8 suspends.

## 6. Test plan (owner phone time; tests are paused)

1. **gpupm1 trial pack** (ROM-RAM, the eff1 trial plus the GPU PM trial). PASS:
   - the int10 checklist and the eff1 expectations;
   - `mali PM trial: PASS ... pd="off"` at about 160 s (or `pd="already off"` if runtime PM
     had already switched it off);
   - `G3D domain off (system suspend)` / `on (kbase power on)` lines;
   - `/sys/kernel/gpu/gpu_pm` with `suspends=1 resumes=1 fenced=0 trial=PASS`;
   - the UI keeps rendering afterwards (a stall of under 1 s at 160 s is expected);
   - none of these: `fenced`, `did not power on`, `system resume without a GPU power-on`,
     WARN/BUG.
2. **Real s2idle**: needs sleep-1's UFS fix (veto #2), so a combined gpu-pm + sleep-1 build.
   Run `echo mem > /sys/power/state` (s2idle), wake with the power key, and check
   `suspends=2 resumes=2` and the UI. Expect the int10 audio refusal (#3) if audio is playing.
3. **Deep (sleep-1)**: the same, with sleep-1's deep request. The G3D domain is off before
   SYS_SLEEP, and the GPU is reset on resume.
4. **Failure path (optional, needs a code fault-injection build)**: force
   `xg_pd_power_on()` to fail once and check `fenced=1`, no SError, kbase "GPU removed", and
   recovery 5 s later with `unfences=1`.

## 7. Risks

- First hardware run of the GPU system-PM path:
  - the domain off/on calls are the runtime path's own (run on hardware with the runtime DTBs),
    but here they run at suspend time, and the first power-on after a suspend now always
    resets the GPU;
  - kbase's own suspend/resume code has never run on this port;
  - `kbase_pm_suspend()` in the trial pauses the UI's GPU work for about 50-200 ms.
- **The register fence is new.** It relies on kbase treating GPU_ID 0 as a removed GPU, and on
  `kbase_reg_read`/`kbase_reg_write` being the only register paths, which holds for every
  access in kbase JM and in our platform code after probe. Recovery after a fence is best
  effort.
- **int10 still cannot suspend until sleep-1's UFS fix (#2) is merged**: this branch removes
  only the GPU veto.
- **Real suspend has not been run.** The trial exercises the same callbacks without a system
  suspend, so device-ordering effects (ACPM resumed before Mali: ACPM probes and registers
  earlier) are verified only by reasoning.
