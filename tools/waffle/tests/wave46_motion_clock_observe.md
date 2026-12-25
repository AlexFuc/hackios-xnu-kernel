# Wave46: read-only evidence for the remaining SSC rejection

Baseline: Wave44 exact 0d6515c79b1c3972a6590b319d13bc6aa54f1e82.
This candidate changes diagnostic observation only. No sensor protocol,
rate, timebase, anchor/rebase rules, 1 second gate, FIFO, ABI, actual
transport or device operations are changed.

## Actual W44 evidence (not a reconstruction)

Read-only analysis of acceptance SHA256
06df9be6eff71c7f90eb9d3e3709bf5614fe66a8bcadbd82bea1a3969b4d56e6
using `wave44_motion_report_stats.py`:

| Stream | First to last mapped Mach ticks | Seq advance | Nominal requested-rate periods | Estimated nominal gap |
|---|---:|---:|---:|---:|
| accel | 819408075 | 3448 | 6828.40 | 3380.40 |
| gyro | 819408075 | 3209 | 6828.40 | 3619.40 |
| mag | 830880000 | 897 | 1731.00 | 834.00 |

The 12 actual points span 36.58 s of host observation time. Accel/mag
have 11 ordered adjacent pairs; gyro 10, with sample 8 repeating sample
7's sequence and mapped tick. All are present and valid uid snapshots.
Mag's 11/11 positive mapped intervals are exact multiples of 480000
Mach ticks, the nominal 50Hz period at 24MHz. The 7833.8 summed nominal
gap is not a measured physical loss rate: requests need not equal actual
DSP rates and the scalar counter bracket is longer and non-atomic.

Over its approximately 39.38 s scalar read bracket W44 recorded rejected
+8086, recovery reports +206, rebases and anchors unchanged, and
late/duplicates/unmapped/untimed unchanged. This narrows the actual
remaining symptom to the forward-raw rejection branch rather than the
Wave37 all-stream clock-rate failure. The real acceptance report contains
no raw SSC ticks, report arrivals or rejected timestamp direction; the
sanitized live diagnostics contain no extra motion timing fields.

Relevant transport paths to investigate only if the new evidence points
to delivery delay: `annibale_adsp.c:831+` GLINK polling, shared receive
cursor and FastRPC backpressure; `annibale_qrtr.c` serialized
`qrtr_calling` callbacks; `annibale_adsp.c:1350+` Waffle IPCC
fallback wait 250ms on / 1000ms display off when audio inactive.
These are verified source paths, NOT confirmed W44 causes. Do not
change them or polling/sampling rates based on aggregate rejections.

## Read-only diagnostic schema

`kern.annibale.motion_clock_accel`, `motion_clock_gyro`, and
`motion_clock_mag` each return one space-separated numeric
key=value row (v=1) or ENXIO on non-Waffle. They perform no transport
work. Copy one stream's observations and state under sensors_lck;
format outside it. One read is coherent for that stream, not an
atomic snapshot across three independent sysctl reads. No axis
values, SUIDs, payloads or absolute timestamps are exported.

- `available`: current service and SUID available (not proof of data).
  `service_generation`: service generation; `ap_hz` actual configured
  platform Mach rate, `raw_hz_assumed` existing 19.2MHz SSC assumption.
- `reports`, `report_samples`: fully validated indications and valid
  forward raw candidates (strictly greater than last accepted raw at
  preflight), independent of the age gate. Not total delivered traffic.
  `report_nonmonotone`: forward-candidate observations that fail
  strict raw/AP order relative to the prior observational endpoint.
  `span_restarts`: AP-forward raw regression restarted only the
  observational segment so an unconfirmed outlier cannot poison it.
- `raw_span` (raw SSC ticks), `ap_span` (Mach ticks): difference
  between current segment endpoints in a service; both zero before
  two comparable reports or after service loss. They permit observation
  of rate/lag but are not fitted into the clock anchor.
- `report_age_valid`, `report_age`: age of last ordered qualifying
  report; `sample_age_valid`, `sample_age`: age of the existing
  published snapshot if available. Ages are Mach ticks; validity must
  be checked before interpreting zero as fresh. A continuing report
  witness and growing sample age implicate post-ingress rejection.
- `max_ap_gap`, `max_raw_gap`: maximum independent report arrival
  and raw gaps within an ordered segment; `max_batch_samples`,
  `max_batch_raw_span`: largest forward candidate count/span in one
  completely validated indication. Raw spans/gaps are SSC ticks.
- `mapped`, `unmapped`, `untimed`, `late`, `duplicates`:
  per-stream dispatch counts in the same classifications as existing
  aggregate counters. `max_mapped_age`: maximum arrival-to-mapped
  interval of accepted AP-mapped samples, in Mach ticks.
- `reject_past`, `reject_future`: on the *already rejected* source
  sample, the mapped timestamp lies respectively behind/ahead of
  report arrival outside the old envelope. `max_past`, `max_future`
  are maximum corresponding residual magnitudes in Mach ticks.
  `reject_no_anchor`, `reject_arithmetic`, `reject_no_report`:
  map unavailable, unrepresentable (including overflow/underflow),
  or no report context. The five counts across three streams sum to
  the unchanged old `motion_clock_rejected` counter for the boot.
  This is a classification, not authorization to promote rejected data.

Counts and maxima are unsigned 64-bit per boot. Complete QMI lengths
bound each report candidate count. Endpoints reset on actual service
loss/replacement; cumulative counts/maxima are never reset by reads.
An observability span restart is not a kernel motion generation change.
Snapshots use a bounded 1152-byte string and fail if it does not fit.
Zero/unknown fields are qualified by availability and age validity.

## Host tests and interpretation

Run `tools/tests/test-adsp-ipcrtr-sensors.py` default,
`--clock-observe-baseline` (exact W44 source), `--clock-native-only`
(non-ARM64E compile), `--clock-scale-baseline` (original Wave37 timebase
negative control). For WSL Windows-created worktrees use the original
shared repository .git as GIT_DIR only for baseline runs. Existing
`tools/waffle/tests/test_wave32_motion_time.py` and
`test_wave31_motion.py` also run unchanged.

Two deliberately synthetic QMI controls at the known W44 clock-domain
configuration (not a fabricated device raw trace) exercise exactly the
same real parser and IOCTLs on W44 and this candidate: 4 gyro rejects
and 4 unchanged gyro snapshots while the other streams advance 8 times,
then 2 genuine fresh gyro samples. One control has mapped samples far
past arrival; the other has mapped samples far in the future. Old W44
aggregate behavior is identical; the new counters classify them
separately. The 60s steady-clock replay still accepts 27000 samples
without rejection, as exact W44 did. Further gates cover duplicate,
late, incomplete protobuf, no anchor, arithmetic overflow, absent
report, actual service generation lifetime, poison/outlier witness
restart, sum conservation with old counters, max-width formatting,
and 20000 real-mutex writer updates / 5000 coherent read snapshots.
ASan/UBSan/Werror; no device or live transport test.

Next measurement: collect all three rows before and after a long
freshness test (several windows), with same source/identity.
Large reject_past deltas and AP ingress gaps can support a targeted
queue/scheduler experiment; reject_future requires investigation of
anchor/outlier/clock-domain rather than polling changes; no-anchor or
arithmetic cause requires separate reconstruction from actual evidence.
Any conclusion must remain conditional on observed directions and
report gaps. Do not infer absolute sensor-camera phase or actual rates
from these host fixtures.
