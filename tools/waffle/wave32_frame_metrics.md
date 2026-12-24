# Wave32 host-only display metrics acceptance

Use the same packaging/build identity, same UI/gesture, same scene and physical
refresh configuration for control/candidate. The older Wave31 acceptance tool
and CI are unchanged. This script consumes a saved one-boot log only:

    python tools/waffle/frame_stats.py RUN.log

The headline display.fps uses ALL valid logged framebuffer report windows,
including low FPS and their waited/abandoned/late counts. These windows are
emitted after work; the result is not elapsed whole-run FPS. Trailing silence
before the next report is unobserved. threshold_filtered is only a secondary
high-rate comparison (default 30 FPS); never use it as the acceptance headline.

For an explicit active workflow, record start/end on the same kernel monotonic
microsecond clock as tl:v. Supply half-open intervals e.g.:

    python tools/waffle/frame_stats.py RUN.log --active-us 100000000:110000000 --active-us 120000000:130000000

For coarse historical logs with no actual tl:v trace, if the operator can
explicitly identify relevant whole report windows, select the inclusive valid
report indices (1-based):

    python tools/waffle/frame_stats.py RUN.log --active-windows 5:10

All windows in that range are retained. Untimestamped aggregate late/abandoned
counters cannot be assigned to arbitrary clock intervals. They are null in
active_intervals; the all-window and explicitly selected report-window
aggregates retain them. No interpolation, random estimates or attribution of
driver counters to the wrong interval.

Per-frame p50/p95/p99 are nearest rank of observed adjacent driver completion
timestamps (tl:v done), microseconds converted into milliseconds. Strict
miss thresholds are >8.330ms and >16.670ms. A long stall is included, not
filtered. Do not infer those from average FPS. The explicit active interval
denominator includes its FULL duration, including edges and stalls, rather
than just the span between fast frames. Boundary delays are reported separately
and never added as fabricated frame gaps. Missing/unbracketed trace and known
loss are explicitly labeled; the observed rate is not a completeness proof.
Do not combine clock-reset/multiple-boots timing. With no real completion
records, FPS for a marked clock interval and percentile results are null.
Unique correctly ordered tl:s -> tl:v pairings report driver submission to
completion only. Legacy tl:s ID at US and current PID/TID formats are parsed;
ambiguous repeated swap IDs are not attributed. Explicit first-frame
milestone uses the kernel's own time. First-touch milestone is polling of a
frame counter, not causal input-to-present. Input-to-present remains null
unless a real causal instrumentation/rig supplies this measurement separately.

These counters include unchanged or aborted flip paths and are not optical
presentation, unique new images, measured physical refresh or user input
latency. Use an external optical/high-speed rig for actual panel refresh and
input-to-photon. Default image has no new instrumentation activated; collect
existing touch_lat=1 trace only in a separately approved diagnostic run.
The ring can truncate; retain observations, but don't declare reproducible
frame timing from incomplete logs. Avoid merging multiple whole log snapshots
into the one-boot input; use one freshly captured log for each separate run.

Offline regression (no handset or network):

    python tools/waffle/test_frame_stats.py

Baseline/candidate compare: total unfiltered observed completion rate for
operator-marked intervals, p50/95/99, lost/late and >8.33/16.67ms, report
coverage, physical optical latency on rig if available. Missing evidence is
unknown, not zero or PASS. A high-rate cutoff is never the acceptance gate.
