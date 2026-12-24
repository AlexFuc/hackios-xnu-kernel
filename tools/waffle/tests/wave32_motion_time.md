# Wave32 motion consumer timing (host verification, no device claim)

The S/14 FIFO wire has a 16-byte header plus up to 32 64-byte records
(2064 bytes), matched to the kernel *annibale_motion_drain_v2* layout.
Legacy 1040-byte S/12 and old single-snapshot commands are unchanged.
Fallback occurs only when the new operation is absent (ENOTTY); busy/empty
EAGAIN remains a retry on the same protocol. Each stream owns its sequence
cursor, raw tick cursor and published AP timestamp watermark. Two bounded
pages preserve bursts, without unlimited allocations.

Use trusted forward raw SSC tick intervals only for one stream in the same
global SSC service epoch. With the observed 19.2 MHz clock, the 96000-tick
test interval is exactly 5 ms even when AP mapping is delayed or adjusted.
No across-stream phase correlation from raw SSC ticks is assumed. AP mapped
estimates must be independently valid, nonzero, forward and no later than
the recorded arrival; only those are used for event timestamps/cross-stream
ordering. AP arrival alone is never used by this consumer as sample time.
An unmapped trusted gyro is integrated privately from its raw dt, but is
not dispatched to HID/CoreMotion/CLHeading and cannot pull cross-sensor
corrections from an ambiguous time. Once mapped samples resume, they restore
the AP time base. A discontinuity, dropped history, invalid raw clock, epoch
change or reopen clears interval state; stale cached values and queued
older epoch callbacks cannot masquerade as fresh sensor values. Anchor
adjustment alone does not alter a valid raw interval. No replacement 25 ms
dt, 0.5 ms minimum or 50 ms maximum clamp; excessive intervals are rejected.
HID synchronous reads reject stale/future/absent times. Orientation/wake
uses mapped, current accel samples only, and a gap clears the pending pickup.

Validation:
- python3 tools/waffle/tests/test_wave32_motion_time.py: ASan/UBSan for actual
  timed FIFO read/order/cursor code, S/14 size, valid/missing AP map, raw
  duplicate/regression, epoch replacement within read, ring-page limit,
  EAGAIN and S/12 fallback, actual Compass consumer, actual HID gyro publish
  (no dispatch when unmapped), measured tiny/long dt and stale cache.
- python3 tools/waffle/tests/test_wave31_motion.py: old S/12 burst and actual
  service poll entry with ENOTTY fallback, scheduler and Metal dirty lookup.
- python3 tools/waffle/tests/test_r36.py WaffleTests.test_compass_filter WaffleTests.test_lift
- Both full waffle_accel.c and waffle_compass26.c compiled with clang
  -target arm64e-apple-ios26 -isysroot [local iPhoneOS16.5.sdk]
  -Os -fblocks -Wall -Wextra -Werror -c to arm64e Mach-O objects (CPU subtype 2).
  Not a linked/signed release, no CI or phone assertion.

Remain open: actual SSC rates, cross-stream clock phase, AP mapping and
epoch recovery under real DSP load, complete IMU/camera VIO calibration,
ARKit tracking-normal, Compass heading, RaiseToWake physical validation.
Do not infer optical camera timing from sensor arrival or inject an assumed
camera delay. Real measurements require separately approved matched build/rig.
