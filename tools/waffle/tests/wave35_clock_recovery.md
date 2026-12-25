# Waffle stalled SSC motion-clock recovery

## What was observed and reproduced

Wave33 device acceptance (exact source `58baac7`, run 20261225T031429Z):
all three motion snapshots returned successfully to the uid 501 probe, but
both `sequence_advance` and `sample_tick_delta` were zero. The probe uses
S/4, S/5 and S/7 (not S/12 or S/14). Consequently these are stale snapshots
at the tested boundary, not proof of an S/14 ABI decoding problem. Wave31's
corresponding device test advanced all three.

Source defect independently reproduced: the previous Waffle preflight and
dispatch both rejected samples farther than 1 second from an established
AP/SSC anchor. Even genuine forward measurements at the same rate remain
rejected forever after a persistent delivery/clock-offset step. A source
faithful QMI -> production parser -> uid501 ioctl host replay with a
synthetic >2s offset step and three separate coherent reports reproduced
*exactly* the same all-zero snapshot advances on unmodified 58baac7
(6 rejected samples, zero S/14 records). The repaired path produced
sequence advances 1/2/1 (accel/gyro/mag), AP tick advances 53,840,000 each,
2 rejected pre-confirmation samples, and 1/2/1 S/14 records. The first new
records carried discontinuity; the second gyro record had the normal
raw-valid and AP-mapped flags. This isolates a concrete defect and safe
recovery, not a measured device root cause.

## Invariant and recovery

* No normal-data change to accepted source-clock ordering, report-relative
  mapping, 64-record FIFO capacity, cursor numbering or S/12/S/14 ABI.
* Only valid, complete indication envelope and real forward source times
  can contribute; at most one observation per stream per indication.
* Existing shared clock must be quiet (no accepted mapped motion across any
  stream for >=1s), and report must contain no normally plausible time.
  An intervening plausible report revokes the accumulated recovery evidence.
* Same source needs >=3 independent forward observations, AP and raw spans
  >=100ms, <=10s, bounded relative drift (elapsed-smaller/4 + 20ms, capped
  at 250ms) and <=250ms individual inter-report offset change.
* An unconfirmed candidate expires after the inclusive 10s AP observation
  window, even when a newer valid forward raw measurement is below that
  candidate's raw value. Strictly newer AP arrival and actual published
  raw watermark are checked first. Backward callbacks, stale/duplicate
  candidate samples, and one extreme outlier cannot confirm recovery.
  The expired candidate does not become a sample: the next valid report
  is only observation 1 of a new hypothesis.
* Confirmed recovery establishes a new *estimated* AP mapping for this
  timing epoch. Clear stale ring contents/legacy snapshots, retain source
  and published AP monotonic watermarks and exact real sequences, set
  discontinuity on first new record per stream. Do not invent missing
  samples, a 1-tick interval, future sample time, hardware counter width or
  optical/physical clock phase. Separate public motion epoch from SSC
  service-generation transaction handling.
* No unconfirmed backward clock jump is treated as a wrap/reset. A truly
  silent hardware raw-reset, no incoming SSC reports, a wrong clock rate
  or one anomalous stream while other streams remain healthy still
  requires evidence and possibly a separately validated driver recovery.
  Do not claim the above host repair proves real-device success.

## Diagnostics / acceptance

Read-only per-boot monotonic counters `kern.annibale.motion_clock_{anchors,
late,duplicates,rejected,unmapped,untimed,recovery_reports,rebases}`.
Measure before/after the same two legacy snapshots; optional missing counters
in old builds are unsupported, not zero. Counter increments have these meanings:

- anchors: initial/min-latency anchor changes or confirmed recovery.
- late: source timestamp behind a per-stream accepted watermark.
- duplicates: source timestamp equals that watermark.
- rejected: outside the safe existing timestamp envelope.
- unmapped: valid raw record with no safe AP timestamp (never fabricate it).
- untimed: absent/zero source timestamp.
- recovery_reports: distinct candidate observations after the common clock
  is quiet (multiple independent streams in an indication may each count).
- rebases: corroborated in-service timing epoch recovery, not normal service
  reconnect.

Fresh legacy snapshots still require actual advancing sequences and times;
S/14 should report new epoch/discontinuity only when appropriate. A rise in
rejected while all snapshots stagnate suggests the old clock gate; a rise
in late suggests source regression, not a confirmed counter bit width.
Unchanged motion counters plus stale snapshots need SSC ingress/service
evidence, not automatic reinitialization or fake values. Service reconnect
starts a new public motion epoch. Keep normal mapping and asynchronous
consumer tests, camera/IMU timing qualification and real synchronized
motion+camera device acceptance separate.

## Host gates

```sh
UBSAN_OPTIONS=halt_on_error=1 ASAN_OPTIONS=halt_on_error=1 python3 tools/tests/test-adsp-ipcrtr-sensors.py
UBSAN_OPTIONS=halt_on_error=1 ASAN_OPTIONS=halt_on_error=1 python3 tools/waffle/tests/test_wave32_motion_time.py
python3 tools/waffle/tests/test_wave31_motion.py
```

First test exercises actual QMI parser, legacy ioctls, S/12/S/14 including
normal 200Hz batches, stale offset recovery, malformed and invalid reports,
repeated/late times, candidate rate/quiet/interleaved-good-report guards,
service reset, and preserved K90/SPU. Second and third exercise actual
userspace transport/fusion paths and legacy reader. All are host tests.
