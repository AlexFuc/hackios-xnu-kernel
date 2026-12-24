# Wave32 clock and EPSS acceptance

## Offline checks

Run the actual QRTR/protobuf host decoder and the fixed sensor ABI:
- `python3 tools/tests/test-adsp-ipcrtr-sensors.py` (strict ASan/UBSan).
- `python3 tools/tests/test-waffle-epss-events.py` (GCC and Clang, strict ASan/UBSan, deterministic scheduler).
- Compile/run `tools/tests/waffle-epss.fixture.c` with C11 and ASan/UBSan.
- `python3 tools/tests/test-annibale-perf3.py` and `python3 tools/tests/test-annibale-cpufreq.py` cover the independent SCMI/K90 path.

## Sensor timing

S/12 retains its old ioctl size and independent sequence-cursor semantics.
S/14 adds each record's original source ticks, AP report arrival, service
generation and flags. The old AP sample time is an estimate; a zero is
honest when no monotone estimate is possible. Same-stream raw deltas within
one service generation are preferable for gyro integration. Do not compare
a sample across missing/discontinuous source time. The clock width and
camera's optical sample offset must be established from real measurements,
not by assuming counter rollover at 32 bits or subtracting a guessed camera delay.

Check the read-only `kern.annibale.motion_clock_{anchors,late,duplicates,rejected,unmapped,untimed}`
counters at rest and under motion, in conjunction with raw source spacing,
arrival delay, service generation and FIFO loss. Measure actual SSC timebase
and gyro/accelerometer sample rates. After a genuine DSP restart, an initial
batch should retain its raw time spacing without replaying old data. Under
motion, compare camera timing against a physical synchronized stimulus.

Do not infer real-device timing accuracy or power savings from synthetic
parser fixtures. Missing source times, compressed display timestamps,
stream-specific delay and true hardware clock drift can differ.

## Optional EPSS deadline wake experiment

Default behavior is unchanged; `waffle_epss_events=1` with `cpufreq=1`
enables a bounded experiment only after the default build passes real-device
acceptance. Do not make this a default based on a host benchmark.
Accepted work-interval start hints require a validated UI interval kind,
a plausible unexpired deadline, and a sustained per-kind frame cadence.
Each wake is at least 8 ms apart; each accepted hint has at most 18 ms
remaining duration. Existing touch wake, temperature and frequency limits
remain in force. The configured CPU temperature sensors must all be fresh
for extra hints; cached/invalid/hot temperatures or high/unknown battery
temperature block additional early lifts. Advisory early wakes do not
advance or reset the periodic policy's thermal/Gaming hysteresis.

Read `kern.annibale.epss_hints_accepted`, `epss_early_wakes`,
`epss_early_lifts`, and `epss_hint_thermal_skips` together with measured
request-vs-actual clocks, battery and thermal logs, UI launch/scroll frame
deadlines (p50/p95/p99), screen-off power, and background-idle wake rate.
Compare same workload, temperature and battery conditions against feature
disabled. Check that 10 Hz idle compositor redraw does not request boosts,
and missed hint notifications still follow the ordinary deadline.
The deterministic host scheduler's 108 ms versus 115 ms decision time
demonstrates policy behavior, not actual silicon transition latency.

Accept only if there are no changes to thermal caps/release, screen-off
behavior, CPU/GPU stability or the K90 SCMI path. If freshness gates are
regularly rejecting hints, leave the feature disabled and investigate
telemetry; do not weaken protections to force speedups.
