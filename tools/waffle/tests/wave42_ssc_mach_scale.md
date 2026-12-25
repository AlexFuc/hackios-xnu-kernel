# Wave42: distinguish SSC QTimer and iOS Mach ticks

This is a correction to the exact Wave37 sensor source
(14bae8efbd3c6d693e67f92f4c63a540821bc94a), not a device result.

## Evidence and scope

* The Waffle SSC driver already describes the ADSP report clock as 19.2 MHz.
  The existing S/14 consumer likewise computes a same-stream raw interval
  using that rate.
* The iOS26 ARM64E platform reconfigures the exported Mach rate from 19.2
  to 24 MHz when the hardware timer is 19.2 MHz:
  `xnu26/patches/78-pexpert%arm%pe_identify_machine.c.patch`. Both hardware
  clock paths and the EL0 fast absolute-time path multiply by 5/4:
  `42-osfmk%arm64%machine_routines.c.patch`,
  `80-osfmk%arm64%locore.s.patch`. The single shared predicate is in
  `xnu/files/osfmk/arm/annibale_mach_timebase.h`.
* Wave37's SSC mapper treated source raw ticks and Mach arrival ticks as
  equal units. At the above rates the mapped time falls behind by 4.8M
  Mach ticks per second. Its old 19.2M-tick envelope is crossed after
  approximately four seconds; repeated reanchors can temporarily restore
  samples but do not repair the rate. Wave31's fallback to arrival/forced
  one-tick monotonicity could let a snapshot progress despite this error.
* In the real Wave37 live acceptance report (SHA256
  78adb1ed409ab8b26360978b8b3a50caaa16127f8a016488b64e676956c46801),
  all three snapshot sequences/ticks were unchanged. Independent scalar
  observations had rejection +936, recovery reports +96, anchors/rebases
  +1; late/duplicates/unmapped/untimed were unchanged. These measurements
  are non-atomic and do not by themselves measure clock frequency or
  prove that rate mismatch is the only hardware failure.

Convert only the interval between two raw source ticks, retaining the
fractional phase of floor(5*raw/4) and rejecting overflow. Use the original
platform helper for bounded AP duration comparisons. The report-age
envelope remains 1 physical second, recovery evidence 100 ms..10 s and
250 ms maximum jitter. CCT freshness remains 2 physical seconds. Native
19.2 MHz and non-ARM64E builds retain the previous units. Preserve raw SSC
fields, ioctl structures, epoch rules, rejection gates, order and rate
requests; do not fabricate an AP sample time or infer a counter rollover.

## Reproducible host evidence

All use the existing QMI SNS_CLIENT parser, two-pass dispatch, actual
IOCTL switch and mocked transport from the pre-existing harness; both
real platform clock helper and real SSC implementation are included.
The 60 second test uses deterministic 20 ms indications from each sensor,
4 samples per accel/gyro report (200 Hz), one per mag report (50 Hz),
raw 19.2 MHz and AP 24 MHz, no added transport jitter. The negative control
reads the exact Wave37 source files using git show, same test input.

| Measure, 60s host replay | Wave37 | Wave42 |
|---|---:|---:|
| Accepted accel/gyro/mag | 9816/9816/2472 | 12000/12000/3000 |
| Rejected | 4896 | 0 |
| Unmapped | 0 | 0 |
| Recovery observations | 192 | 0 |
| Rebases / anchor changes | 12 / 13 | 0 / 1 |
| First mapped AP interval (Mach ticks) | 96000 (4 ms) | 120000 (5 ms) |
| Individual stale repeated snapshots | 1584 | 0 |
| Overlapping all-stale windows >=700ms | 120 | 0 |
| Missing snapshots | 0 | 0 |

The 700ms windows are overlapping synthetic sampling windows, not
independent device trials. The fix does not change requested sample rate
or claim the actual hardware emits 200/200/50 Hz.

Commands (host Clang, ASan/UBSan, -Wall -Wextra -Werror):

```sh
python3 -u tools/tests/test-adsp-ipcrtr-sensors.py
python3 -u tools/tests/test-adsp-ipcrtr-sensors.py --clock-scale-baseline
python3 -u tools/tests/test-adsp-ipcrtr-sensors.py --clock-native-only
python3 -u tools/waffle/tests/test_wave32_motion_time.py
python3 -u tools/waffle/tests/test_wave31_motion.py
```

For a Windows-created worktree in WSL, point GIT_DIR at the original shared
repository's .git for the negative-control command only. The default and
native-only tests do not require git object access.

Tests also exercise exact fractional phase near UINT64_MAX, overflow and
underflow, 1s near boundary, 10s candidate expiry at 240M AP ticks, duplicate
and malformed inputs, true offset-step recovery, S/12 and S/14 continuity,
CCT 48M tick freshness cutoff on scaled time, and old native/consumer/SPU
regressions. Verify the next actual build with sufficient duration spanning
multiple former 5s rejection/rebase cycles; all three legacy and S/14 streams
must advance and retain forward times. Measure actual rates and AP phase
when legally/physically authorized, rather than inferring calibration or
ARKit success from a synthetic stable stream.
